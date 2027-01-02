/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_binary_archive.mm - Native Objective-C++ MTLBinaryArchive
 * backed by "GRBA" v4 containers with strict FailOnBinaryArchiveMiss semantics.
 */
#import "gm_native_objc_binary_archive.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_mesh.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_shell.h"
#import "gm_native_objc_tile.h"
#import "gm_native_objc_dynlib.h"
#include "gm_native_vft_pure.h"

#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif

#include "amd/common/ac_gpu_info.h"

#import <objc/message.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

static constexpr uint32_t kNativeBinaryArchiveAbiVer = 7u;

void add_ba_protocol(Class cls) {
    Protocol *p = objc_getProtocol("MTLBinaryArchive");
    if (p && !class_conformsToProtocol(cls, p)) {
        class_addProtocol(cls, p);
    }
}

NSErrorDomain ba_error_domain(void) {
#if defined(__MAC_11_0)
    if (@available(macOS 11.0, *)) {
        return MTLBinaryArchiveDomain;
    }
#endif
    return @"MTLBinaryArchiveDomain";
}

void copy_func_constants(GarnetNativeFunction *fn,
                         std::vector<gm::native::FunctionConstantEntry> &out) {
    out.clear();
    const auto &fcs = [fn gmFuncConstants];
    out.reserve(fcs.size());
    for (const auto &b : fcs) {
        gm::native::FunctionConstantEntry e;
        e.index = b.index;
        e.type = b.type;
        const size_t n = std::min<size_t>(b.size, sizeof(b.data));
        e.data.assign(b.data, b.data + n);
        out.push_back(std::move(e));
    }
}

gm::native::Sha256Digest function_digest(GarnetNativeFunction *fn) {
    gm::native::Sha256 h;
    h.update_u32(static_cast<uint32_t>(fn.functionType));
    NSString *name = [fn name];
    NSString *entry = [fn gmEntryName];
    h.update_len_str(name ? std::string(name.UTF8String ?: "") : std::string());
    h.update_len_str(entry ? std::string(entry.UTF8String ?: "") : std::string());
    NSData *bc = [fn gmBitcodeData];
    h.update_len_bytes(bc.bytes, bc ? static_cast<size_t>(bc.length) : 0u);
    std::vector<gm::native::FunctionConstantEntry> constants;
    copy_func_constants(fn, constants);
    std::sort(constants.begin(), constants.end(), [](const auto &a, const auto &b) {
        return a.index < b.index;
    });
    h.update_u32(static_cast<uint32_t>(constants.size()));
    for (const auto &constant : constants) {
        h.update_u32(constant.index);
        h.update_u32(constant.type);
        h.update_len_bytes(constant.data.data(), constant.data.size());
    }
    return h.finish();
}

void append_linked_function_digests(id linked, std::vector<gm::native::Sha256Digest> &out) {
    if (!linked) return;
    auto append = [&out](id functions) {
        for (id obj in functions) {
            if ([obj isKindOfClass:[GarnetNativeFunction class]]) {
                out.push_back(function_digest(static_cast<GarnetNativeFunction *>(obj)));
            }
        }
    };
    append([linked respondsToSelector:@selector(functions)] ? [linked functions] : nil);
    append([linked respondsToSelector:@selector(privateFunctions)] ? [linked privateFunctions] : nil);
    append([linked respondsToSelector:@selector(binaryFunctions)] ? [linked binaryFunctions] : nil);
    NSDictionary *groups = [linked respondsToSelector:@selector(groups)] ? [linked groups] : nil;
    for (id key in groups) {
        append(groups[key]);
    }
}

void append_preloaded_function_digests(NSArray *libraries,
                                       std::vector<gm::native::Sha256Digest> &out) {
    for (id obj in libraries) {
        if (![obj isKindOfClass:[GarnetNativeDynamicLibrary class]]) continue;
        auto *library = static_cast<GarnetNativeDynamicLibrary *>(obj);
        std::set<std::string> symbols([library gmContainer].symbols.begin(),
                                      [library gmContainer].symbols.end());
        for (const std::string &symbol : symbols) {
            std::vector<uint8_t> bitcode;
            std::string entry;
            if (![library gmResolveSymbol:[NSString stringWithUTF8String:symbol.c_str()]
                              outBitcode:bitcode
                            outEntryName:entry]) {
                continue;
            }
            gm::native::Sha256 h;
            h.update_len_str(symbol);
            h.update_len_str(entry);
            h.update_len_bytes(bitcode.data(), bitcode.size());
            out.push_back(h.finish());
        }
    }
}

uint64_t descriptor_option_value(id descriptor, SEL selector) {
    if (!descriptor || ![descriptor respondsToSelector:selector]) return 0u;
    return static_cast<uint64_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, selector));
}

gm::native::Sha256Digest derive_linked_compute_archive_key(
    const gm::native::Sha256Digest &baseKey,
    uint32_t maxTotalThreads,
    const std::vector<gm::native::Sha256Digest> &linkedDigests,
    const std::unordered_map<std::string, std::vector<std::string>> &linkedGroups,
    const std::vector<gm::native::Sha256Digest> &preloadedDigests) {
    gm::native::Sha256 h;
    static constexpr char kDomain[] = "GARNET-GRBA-V4-COMPUTE-LINKED";
    h.update(kDomain, sizeof(kDomain) - 1u);
    h.update(baseKey.data(), baseKey.size());
    h.update_u32(maxTotalThreads);

    auto hashSortedDigests = [&h](const std::vector<gm::native::Sha256Digest> &digests) {
        std::vector<gm::native::Sha256Digest> sorted = digests;
        std::sort(sorted.begin(), sorted.end());
        h.update_u32(static_cast<uint32_t>(sorted.size()));
        for (const auto &d : sorted) {
            h.update(d.data(), d.size());
        }
    };
    hashSortedDigests(linkedDigests);
    hashSortedDigests(preloadedDigests);

    std::vector<std::string> groupKeys;
    groupKeys.reserve(linkedGroups.size());
    for (const auto &kv : linkedGroups) {
        groupKeys.push_back(kv.first);
    }
    std::sort(groupKeys.begin(), groupKeys.end());
    h.update_u32(static_cast<uint32_t>(groupKeys.size()));
    for (const std::string &gk : groupKeys) {
        h.update_len_str(gk);
        std::vector<std::string> members = linkedGroups.at(gk);
        std::sort(members.begin(), members.end());
        h.update_u32(static_cast<uint32_t>(members.size()));
        for (const std::string &m : members) {
            h.update_len_str(m);
        }
    }
    return h.finish();
}

} // namespace

@implementation GarnetNativeBinaryArchive {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::mutex _mu;
    gm::native::ba::ArchiveContainer _container;
}

+ (void)initialize {
    if (self == [GarnetNativeBinaryArchive class]) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            add_ba_protocol(self);
        });
    }
}

+ (NSError *)gmBinaryArchiveError:(NSInteger)code detail:(NSString *)detail {
    return [NSError errorWithDomain:ba_error_domain()
                               code:code
                           userInfo:@{NSLocalizedDescriptionKey : detail ?: @"binary archive error"}];
}

+ (BOOL)gmArchiveEnvForCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                     outEnv:(gm::native::ba::ArchiveEnv &)outEnv
                      error:(NSError * _Nullable * _Nullable)error {
    outEnv = {};
    if (!core) {
        if (error) {
            *error = [self gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                         detail:@"device core unavailable"];
        }
        return NO;
    }
    const struct radeon_info *radInfo = nullptr;
    {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (error) {
                *error = [self gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                             detail:@"device compute runner not initialized"];
            }
            return NO;
        }
        radInfo = core->runner->radeon_info();
    }
    if (!radInfo) {
        if (error) {
            *error = [self gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                         detail:@"device radeon_info unavailable"];
        }
        return NO;
    }
    outEnv.gfx_level = static_cast<uint32_t>(radInfo->gfx_level);
    outEnv.garnet_abi_version = kNativeBinaryArchiveAbiVer;
    outEnv.compiler_info_digest = gm::native::compute_compiler_info_digest(
        &radInfo->compiler_info, static_cast<uint32_t>(radInfo->family), radInfo->chip_rev);
#ifdef GARNET_MESA_COMMIT
    outEnv.mesa_commit = GARNET_MESA_COMMIT;
#else
    outEnv.mesa_commit = "unknown";
#endif
#ifdef GARNET_AIR_COMPILER_DIGEST
    /* A new AIR front end must not be served machine code produced by an older one. */
    outEnv.mesa_commit += "+" GARNET_AIR_COMPILER_DIGEST;
#endif
    return YES;
}

+ (BOOL)gmBuildComputeKeyForFunction:(GarnetNativeFunction *)fn
                          supportIcb:(BOOL)supportIcb
                                 env:(const gm::native::ba::ArchiveEnv &)env
                              outKey:(gm::native::Sha256Digest &)outKey {
    if (!fn || ![fn isKindOfClass:[GarnetNativeFunction class]]) {
        return NO;
    }
    NSData *bc = [fn gmBitcodeData];
    NSString *entry = [fn gmEntryName];
    if (!bc || bc.length == 0 || !entry || entry.length == 0) {
        return NO;
    }
    gm::native::ba::ComputeKeyInput ki;
    ki.air_bitcode = static_cast<const uint8_t *>(bc.bytes);
    ki.air_bitcode_size = static_cast<size_t>(bc.length);
    ki.entry_name = entry.UTF8String;
    copy_func_constants(fn, ki.func_constants);
    ki.support_icb = supportIcb ? true : false;
    ki.env = env;
    outKey = gm::native::ba::compute_archive_compute_key(ki);
    return YES;
}

+ (BOOL)gmBuildRenderKeyForDescriptor:(MTLRenderPipelineDescriptor *)rpd
                                  env:(const gm::native::ba::ArchiveEnv &)env
                               outKey:(gm::native::Sha256Digest &)outKey {
    if (!rpd || ![rpd isKindOfClass:[MTLRenderPipelineDescriptor class]]) {
        return NO;
    }
    id vsObj = rpd.vertexFunction;
    id fsObj = rpd.fragmentFunction;
    if (![vsObj isKindOfClass:[GarnetNativeFunction class]]) {
        return NO;
    }
    auto *vsFn = static_cast<GarnetNativeFunction *>(vsObj);
    NSData *vsBc = [vsFn gmBitcodeData];
    NSString *vsEntry = [vsFn gmEntryName];
    if (!vsBc || vsBc.length == 0 || !vsEntry || vsEntry.length == 0) {
        return NO;
    }

    gm::native::ba::RenderKeyInput ki;
    ki.vs_bitcode = static_cast<const uint8_t *>(vsBc.bytes);
    ki.vs_bitcode_size = static_cast<size_t>(vsBc.length);
    ki.vs_entry_name = vsEntry.UTF8String;
    copy_func_constants(vsFn, ki.vs_func_constants);

    if (fsObj) {
        if (![fsObj isKindOfClass:[GarnetNativeFunction class]]) {
            return NO;
        }
        auto *fsFn = static_cast<GarnetNativeFunction *>(fsObj);
        NSData *fsBc = [fsFn gmBitcodeData];
        NSString *fsEntry = [fsFn gmEntryName];
        if (!fsBc || fsBc.length == 0 || !fsEntry || fsEntry.length == 0) {
            return NO;
        }
        ki.has_fs = true;
        ki.fs_bitcode = static_cast<const uint8_t *>(fsBc.bytes);
        ki.fs_bitcode_size = static_cast<size_t>(fsBc.length);
        ki.fs_entry_name = fsEntry.UTF8String;
        copy_func_constants(fsFn, ki.fs_func_constants);
    }

    ki.sample_count = static_cast<uint32_t>(rpd.sampleCount);
    ki.alpha_to_coverage = rpd.isAlphaToCoverageEnabled ? true : false;
    ki.alpha_to_one = rpd.isAlphaToOneEnabled ? true : false;
    ki.depth_format = static_cast<uint32_t>(rpd.depthAttachmentPixelFormat);
    ki.stencil_format = static_cast<uint32_t>(rpd.stencilAttachmentPixelFormat);
    ki.max_vertex_amp_count = static_cast<uint32_t>(rpd.maxVertexAmplificationCount);
    ki.is_rasterization_enabled = rpd.isRasterizationEnabled ? true : false;
    ki.input_primitive_topology = static_cast<uint32_t>(rpd.inputPrimitiveTopology);
    ki.max_tessellation_factor = static_cast<uint32_t>(rpd.maxTessellationFactor);
    ki.tessellation_factor_step = static_cast<uint32_t>(rpd.tessellationFactorStepFunction);
    ki.tessellation_factor_format = static_cast<uint32_t>(rpd.tessellationFactorFormat);
    ki.tessellation_winding_order = static_cast<uint32_t>(rpd.tessellationOutputWindingOrder);
    ki.tessellation_partition_mode = static_cast<uint32_t>(rpd.tessellationPartitionMode);
    ki.support_icb = rpd.supportIndirectCommandBuffers ? true : false;
    if ([rpd respondsToSelector:@selector(vertexLinkedFunctions)]) {
        append_linked_function_digests(rpd.vertexLinkedFunctions, ki.linked_function_digests);
    }
    if ([rpd respondsToSelector:@selector(fragmentLinkedFunctions)]) {
        append_linked_function_digests(rpd.fragmentLinkedFunctions, ki.linked_function_digests);
    }
    if ([rpd respondsToSelector:@selector(vertexPreloadedLibraries)]) {
        append_preloaded_function_digests(rpd.vertexPreloadedLibraries, ki.preloaded_function_digests);
    }
    if ([rpd respondsToSelector:@selector(fragmentPreloadedLibraries)]) {
        append_preloaded_function_digests(rpd.fragmentPreloadedLibraries, ki.preloaded_function_digests);
    }

    for (uint32_t i = 0u; i < gm::native::ba::kMaxColorTargets; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
        if (!ca) continue;
        auto &ck = ki.colors[i];
        ck.pixel_format = static_cast<uint32_t>(ca.pixelFormat);
        ck.blend_enable = ca.isBlendingEnabled ? 1u : 0u;
        ck.write_mask = static_cast<uint8_t>(ca.writeMask & 0xFu);
        ck.src_rgb = static_cast<uint32_t>(ca.sourceRGBBlendFactor);
        ck.dst_rgb = static_cast<uint32_t>(ca.destinationRGBBlendFactor);
        ck.op_rgb = static_cast<uint32_t>(ca.rgbBlendOperation);
        ck.src_alpha = static_cast<uint32_t>(ca.sourceAlphaBlendFactor);
        ck.dst_alpha = static_cast<uint32_t>(ca.destinationAlphaBlendFactor);
        ck.op_alpha = static_cast<uint32_t>(ca.alphaBlendOperation);
    }
    if (rpd.vertexDescriptor) {
        MTLVertexDescriptor *vd = rpd.vertexDescriptor;
        for (uint32_t i = 0u; i < 31u; ++i) {
            MTLVertexBufferLayoutDescriptor *ld = vd.layouts[i];
            if (ld && ld.stride != 0) {
                gm::native::ba::VertexLayoutKeyDesc lk;
                lk.index = i;
                lk.stride = static_cast<uint32_t>(ld.stride);
                lk.step_function = static_cast<uint32_t>(ld.stepFunction);
                lk.step_rate = static_cast<uint32_t>(ld.stepRate);
                ki.vertex_layouts.push_back(lk);
            }
            MTLVertexAttributeDescriptor *ad = vd.attributes[i];
            if (ad && ad.format != MTLVertexFormatInvalid) {
                gm::native::ba::VertexAttribKeyDesc ak;
                ak.index = i;
                ak.format = static_cast<uint32_t>(ad.format);
                ak.buffer_index = static_cast<uint32_t>(ad.bufferIndex);
                ak.offset = static_cast<uint32_t>(ad.offset);
                ki.vertex_attribs.push_back(ak);
            }
        }
    }
    ki.env = env;
    outKey = gm::native::ba::compute_archive_render_key(ki);
    return YES;
}

+ (BOOL)gmBuildFunctionKeyForDescriptor:(MTLFunctionDescriptor *)fd
                                 baseFn:(GarnetNativeFunction *)baseFn
                                    env:(const gm::native::ba::ArchiveEnv &)env
                                 outKey:(gm::native::Sha256Digest &)outKey {
    if (!fd || !baseFn) {
        return NO;
    }
    NSData *bc = [baseFn gmBitcodeData];
    NSString *entry = [baseFn gmEntryName];
    if (!bc || bc.length == 0 || !entry || entry.length == 0) {
        return NO;
    }
    gm::native::ba::FunctionKeyInput ki;
    ki.air_bitcode = static_cast<const uint8_t *>(bc.bytes);
    ki.air_bitcode_size = static_cast<size_t>(bc.length);
    ki.entry_name = entry.UTF8String;
    copy_func_constants(baseFn, ki.func_constants);
    ki.function_type = static_cast<uint32_t>(baseFn.functionType);
    if ([fd respondsToSelector:@selector(specializedName)]) {
        NSString *specialized = [fd performSelector:@selector(specializedName)];
        if (specialized) ki.specialized_name = specialized.UTF8String ?: "";
    }
    ki.descriptor_options = descriptor_option_value(fd, @selector(options));
    ki.env = env;
    outKey = gm::native::ba::compute_archive_function_key(ki);
    return YES;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !device || ![descriptor isKindOfClass:[MTLBinaryArchiveDescriptor class]]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorInvalidFile
                              detail:@"newBinaryArchiveWithDescriptor: invalid device or descriptor"];
        }
        return nil;
    }
    gm::native::ba::ArchiveEnv env;
    if (![GarnetNativeBinaryArchive gmArchiveEnvForCore:core outEnv:env error:error]) {
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _container.env = env;

    MTLBinaryArchiveDescriptor *bd = static_cast<MTLBinaryArchiveDescriptor *>(descriptor);
    if (bd.url) {
        if (![bd.url isFileURL] || !bd.url.fileSystemRepresentation || !bd.url.fileSystemRepresentation[0]) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorInvalidFile
                                  detail:@"binary archive URL must be a valid local file URL"];
            }
            return nil;
        }
        std::vector<uint8_t> bytes;
        std::string ioErr;
        const auto rst = gm::native::ba::read_archive_file_nofollow(
            bd.url.fileSystemRepresentation, bytes, &ioErr);
        if (rst != gm::native::CacheStatus::Ok) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorInvalidFile
                                  detail:[NSString stringWithUTF8String:ioErr.c_str()]];
            }
            return nil;
        }
        gm::native::ba::ArchiveContainer loaded;
        std::string parseErr;
        const auto dst = gm::native::ba::deserialize_grba_v4(
            bytes.data(), bytes.size(), &env, loaded, &parseErr);
        if (dst != gm::native::CacheStatus::Ok) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorInvalidFile
                                  detail:[NSString stringWithUTF8String:parseErr.c_str()]];
            }
            return nil;
        }
        _container = std::move(loaded);
    }
    return self;
}

- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                            error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!descriptor || ![descriptor.computeFunction isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"computeFunction must be a valid GarnetNativeFunction"];
        }
        return NO;
    }
    auto *fn = static_cast<GarnetNativeFunction *>(descriptor.computeFunction);
    GarnetDevice *dev = _device;
    if (!dev || fn.device != dev || fn.functionType != MTLFunctionTypeKernel) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"computeFunction device mismatch or wrong function type"];
        }
        return NO;
    }
    fn = gm::native::mtl::function_with_stage_input(fn, descriptor.stageInputDescriptor, error);
    if (!fn) return NO;

    const NSUInteger maxThreads = descriptor.maxTotalThreadsPerThreadgroup;
    if (maxThreads > gm::native::mtl::kMaxThreadsPerTG) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"maxTotalThreadsPerThreadgroup exceeds device limit"];
        }
        return NO;
    }

    NSData *bc = [fn gmBitcodeData];
    NSString *entry = [fn gmEntryName];
    if (!bc || bc.length == 0 || !entry || entry.length == 0) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"computeFunction missing AIR bitcode"];
        }
        return NO;
    }

    std::vector<gm::native::NativeExternalLinkedTarget> extTargets;
    std::unordered_set<std::string> existingExtSyms;
    for (id libObj in descriptor.preloadedLibraries) {
        if (![libObj isKindOfClass:[GarnetNativeDynamicLibrary class]] ||
            static_cast<GarnetNativeDynamicLibrary *>(libObj).device != dev) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"preloadedLibraries entry must be a GarnetNativeDynamicLibrary on this device"];
            }
            return NO;
        }
        auto *dl = static_cast<GarnetNativeDynamicLibrary *>(libObj);
        for (const std::string &sym : [dl gmContainer].symbols) {
            std::vector<uint8_t> bcVec;
            std::string entryStr;
            if (![dl gmResolveSymbol:[NSString stringWithUTF8String:sym.c_str()]
                          outBitcode:bcVec
                        outEntryName:entryStr]) {
                if (error) {
                    *error = [GarnetNativeBinaryArchive
                        gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                      detail:[NSString stringWithFormat:@"failed resolving preloaded symbol %s",
                                                                        sym.c_str()]];
                }
                return NO;
            }
            if (!existingExtSyms.insert(entryStr).second) {
                continue;
            }
            gm::native::NativeExternalLinkedTarget et;
            et.bitcode = std::move(bcVec);
            et.entry_name = std::move(entryStr);
            extTargets.push_back(std::move(et));
        }
    }

    MTLLinkedFunctions *linked = descriptor.linkedFunctions;
    NSMutableArray<id> *linkedFuncs = [NSMutableArray array];
    std::unordered_map<std::string, std::vector<std::string>> rawGroups;
    if (linked) {
        if (linked.functions.count) [linkedFuncs addObjectsFromArray:linked.functions];
        if (linked.privateFunctions.count) [linkedFuncs addObjectsFromArray:linked.privateFunctions];
        if (linked.binaryFunctions.count) [linkedFuncs addObjectsFromArray:linked.binaryFunctions];
        if (linked.groups.count) {
            for (id gkey in linked.groups) {
                if (![gkey isKindOfClass:[NSString class]] || [(NSString *)gkey length] == 0) {
                    if (error) {
                        *error = [GarnetNativeBinaryArchive
                            gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                          detail:@"linkedFunctions.groups key must be a non-empty NSString"];
                    }
                    return NO;
                }
                id gval = linked.groups[gkey];
                if (![gval isKindOfClass:[NSArray class]]) {
                    if (error) {
                        *error = [GarnetNativeBinaryArchive
                            gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                          detail:@"linkedFunctions.groups value must be an NSArray"];
                    }
                    return NO;
                }
                std::vector<std::string> members;
                for (id gfObj in static_cast<NSArray *>(gval)) {
                    if (![gfObj isKindOfClass:[GarnetNativeFunction class]] ||
                        [(GarnetNativeFunction *)gfObj device] != dev) {
                        if (error) {
                            *error = [GarnetNativeBinaryArchive
                                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                              detail:@"linkedFunctions.groups function must belong to this device"];
                        }
                        return NO;
                    }
                    NSString *gen = [static_cast<GarnetNativeFunction *>(gfObj) gmEntryName];
                    if (!gen || gen.length == 0) {
                        if (error) {
                            *error = [GarnetNativeBinaryArchive
                                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                              detail:@"linkedFunctions.groups function missing entry name"];
                        }
                        return NO;
                    }
                    members.emplace_back(gen.UTF8String);
                    [linkedFuncs addObject:gfObj];
                }
                if (!members.empty()) {
                    rawGroups.emplace(std::string([(NSString *)gkey UTF8String]), std::move(members));
                }
            }
        }
    }

    std::vector<gm::native::dynlib::CrossLibLinkedCandidate> candidates;
    std::vector<std::string> pubNames;
    NSMutableArray<GarnetNativeFunction *> *validatedLinked = [NSMutableArray array];
    for (id lfObj in linkedFuncs) {
        if (![lfObj isKindOfClass:[GarnetNativeFunction class]] ||
            [(GarnetNativeFunction *)lfObj device] != dev) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"linked function must belong to this device"];
            }
            return NO;
        }
        auto *lfn = static_cast<GarnetNativeFunction *>(lfObj);
        NSString *ename = [lfn gmEntryName];
        if (!ename || ename.length == 0) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"linked function missing entry name"];
            }
            return NO;
        }
        NSString *lname = [lfn name];
        std::string symStr(ename.UTF8String);
        std::string linkStr = (lname && lname.length > 0) ? std::string(lname.UTF8String) : symStr;
        const bool hasAlias = (linkStr != symStr);
        NSData *lbc = [lfn gmBitcodeData];
        const bool sameLib =
            bc && lbc && [lbc isEqualToData:bc] && [lfn gmFuncConstants].empty() && !hasAlias;
        if (!sameLib && (!lbc || lbc.length == 0)) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"cross-library linked function missing AIR bitcode"];
            }
            return NO;
        }
        gm::native::dynlib::CrossLibLinkedCandidate cand;
        cand.entry_name = std::move(symStr);
        cand.link_name = linkStr;
        cand.bitcode = (!sameLib && lbc) ? static_cast<const uint8_t *>(lbc.bytes) : nullptr;
        cand.bitcode_len = (!sameLib && lbc) ? static_cast<size_t>(lbc.length) : 0u;
        cand.same_library = sameLib;
        pubNames.push_back(std::move(linkStr));
        candidates.push_back(std::move(cand));
        [validatedLinked addObject:lfn];
    }

    std::string lerr;
    if (!candidates.empty()) {
        gm::native::dynlib::CrossLibLinkedPlan crossPlan;
        if (!gm::native::dynlib::plan_cross_library_linked_targets(candidates, crossPlan, lerr)) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:[NSString stringWithUTF8String:lerr.c_str()]];
            }
            return NO;
        }
        for (size_t idx : crossPlan.external_candidate_idxs) {
            const auto &c = candidates[idx];
            const std::string &dedupKey = c.link_name.empty() ? c.entry_name : c.link_name;
            if (!existingExtSyms.insert(dedupKey).second) {
                continue;
            }
            gm::native::NativeExternalLinkedTarget et;
            et.bitcode.assign(c.bitcode, c.bitcode + c.bitcode_len);
            et.entry_name = c.entry_name;
            et.link_name = c.link_name;
            et.func_constants = [validatedLinked[idx] gmFuncConstants];
            extTargets.push_back(std::move(et));
        }
    }

    std::vector<std::string> linkedFunctionNames;
    std::unordered_map<std::string, std::vector<std::string>> linkedFunctionGroups;
    if (!pubNames.empty() || !rawGroups.empty()) {
        if (!gm::native::vft::collect_linked_function_groups(
                pubNames, {}, rawGroups, linkedFunctionNames, linkedFunctionGroups, lerr)) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:[NSString stringWithUTF8String:lerr.c_str()]];
            }
            return NO;
        }
    }

    gm::native::ba::ArchiveEnv env;
    if (![GarnetNativeBinaryArchive gmArchiveEnvForCore:_core outEnv:env error:error]) {
        return NO;
    }
    gm::native::Sha256Digest key;
    if (![GarnetNativeBinaryArchive gmBuildComputeKeyForFunction:fn
                                                      supportIcb:descriptor.supportIndirectCommandBuffers
                                                             env:env
                                                          outKey:key]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"failed computing canonical compute archive key"];
        }
        return NO;
    }
    const bool hasExtended =
        descriptor.preloadedLibraries.count > 0 ||
        linkedFuncs.count > 0 ||
        !linkedFunctionGroups.empty() ||
        maxThreads > 0;
    if (hasExtended) {
        std::vector<gm::native::Sha256Digest> linkedDigests;
        std::vector<gm::native::Sha256Digest> preloadedDigests;
        append_linked_function_digests(linked, linkedDigests);
        append_preloaded_function_digests(descriptor.preloadedLibraries, preloadedDigests);
        key = derive_linked_compute_archive_key(
            key, static_cast<uint32_t>(maxThreads), linkedDigests, linkedFunctionGroups, preloadedDigests);
    }

    uint32_t reqd[3] = {0u, 0u, 0u};
    uint32_t defLocal[3] = {64u, 1u, 1u};
    [fn gmCopyReqdWGSize:reqd];
    gm::native::mtl::choose_default_local_size(reqd, defLocal);
    if (maxThreads > 0 && reqd[0] == 0u && reqd[1] == 0u && reqd[2] == 0u) {
        defLocal[0] = std::min<uint32_t>(defLocal[0], static_cast<uint32_t>(maxThreads));
    }

    gm::native::NativeCompiledKernel compiled;
    gm::native::NativeShaderUploadDesc up;
    std::vector<uint32_t> codeDwords;
    std::string cerr;
    {
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"compute runner not initialized"];
            }
            return NO;
        }
        if (!_core->runner->compile_air_bitcode_fc(
                static_cast<const uint8_t *>(bc.bytes),
                static_cast<size_t>(bc.length),
                std::string(entry.UTF8String),
                defLocal,
                false,
                [fn gmFuncConstants],
                compiled,
                cerr,
                false,
                &up,
                &codeDwords,
                linkedFunctionNames.empty() ? nullptr : &linkedFunctionNames,
                extTargets.empty() ? nullptr : &extTargets,
                false,
                linkedFunctionGroups.empty() ? nullptr : &linkedFunctionGroups,
                false, true, &_core->runnerMutex)) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:[NSString stringWithFormat:@"compute archive compile failed: %s",
                                                                    cerr.c_str()]];
            }
            return NO;
        }
    }

    gm::native::ba::ArchiveComputePayload payload;
    payload.shader_config.num_sgprs = up.num_sgprs;
    payload.shader_config.num_vgprs = up.num_vgprs;
    payload.shader_config.num_shared_vgprs = up.num_shared_vgprs;
    payload.shader_config.spilled_sgprs = up.spilled_sgprs;
    payload.shader_config.spilled_vgprs = up.spilled_vgprs;
    payload.shader_config.lds_size = up.lds_bytes;
    payload.shader_config.float_mode = up.float_mode;
    payload.shader_config.scratch_bytes_per_wave = up.scratch_bytes_per_wave;
    payload.shader_config.flags = up.wgp_mode ? 1u : 0u;
    payload.shader_config.wave_size = up.wave_size;
    payload.shader_config.exec_size_bytes = up.exec_size_bytes;
    payload.wave_size = up.wave_size;
    payload.num_user_sgprs = up.num_user_sgprs;
    payload.inline_buffer_mask = up.inline_buffer_mask;
    payload.exec_size_bytes = up.exec_size_bytes;
    payload.flags = (up.uses_tg_size_sgpr ? 1u : 0u) |
                    (up.uses_simdgroup_32 ? 2u : 0u) |
                    (up.uses_grid_tiles ? 4u : 0u) |
                    (descriptor.supportIndirectCommandBuffers ? 8u : 0u);
    payload.bindings = up.bindings->to_words();
    payload.local_size[0] = defLocal[0];
    payload.local_size[1] = defLocal[1];
    payload.local_size[2] = defLocal[2];
    payload.code_dwords = std::move(codeDwords);
    payload.entry_name = entry.UTF8String;

    gm::native::ba::ArchiveEntry ae;
    ae.kind = gm::native::ba::ArchiveEntryKind::Compute;
    ae.key = key;
    gm::native::ba::encode_compute_payload(payload, ae.payload);

    std::lock_guard<std::mutex> lock(_mu);
    const auto ust = gm::native::ba::upsert_archive_entry(_container, std::move(ae));
    if (ust != gm::native::CacheStatus::Ok) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"failed inserting compute entry into binary archive"];
        }
        return NO;
    }
    return YES;
}

- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                           error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    GarnetDevice *dev = _device;
    if (!dev || !descriptor || ![descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"invalid render pipeline descriptor"];
        }
        return NO;
    }
    gm::native::ba::ArchiveEnv env;
    if (![GarnetNativeBinaryArchive gmArchiveEnvForCore:_core outEnv:env error:error]) {
        return NO;
    }
    gm::native::Sha256Digest key;
    if (![GarnetNativeBinaryArchive gmBuildRenderKeyForDescriptor:descriptor env:env outKey:key]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"failed computing canonical render archive key"];
        }
        return NO;
    }

    /* Clone descriptor and strip binaryArchives to avoid recursive lookup. */
    MTLRenderPipelineDescriptor *cloned = [descriptor copy];
    cloned.binaryArchives = nil;

    gm::native::ba::ArchiveRenderPayload rpay;
    NSError *rerr = nil;
    GarnetNativeRenderPipelineState *pso =
        [[GarnetNativeRenderPipelineState alloc] initWithCore:_core
                                                       device:dev
                                                   descriptor:cloned
                                            outArchivePayload:&rpay
                                                        error:&rerr];
    if (!pso) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:rerr.localizedDescription ?: @"render archive compile failed"];
        }
        return NO;
    }

    gm::native::ba::ArchiveEntry ae;
    ae.kind = gm::native::ba::ArchiveEntryKind::Render;
    ae.key = key;
    gm::native::ba::encode_render_payload(rpay, ae.payload);

    std::lock_guard<std::mutex> lock(_mu);
    const auto ust = gm::native::ba::upsert_archive_entry(_container, std::move(ae));
    if (ust != gm::native::CacheStatus::Ok) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"failed inserting render entry into binary archive"];
        }
        return NO;
    }
    return YES;
}

/* A tile pipeline is its kernel, so it is stored as the compute entry its creation looks up. */
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                               error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    /* The descriptor's setter aborts the process on a missing function, so it has to be caught here. */
    if (![descriptor isKindOfClass:[MTLTileRenderPipelineDescriptor class]] || !descriptor.tileFunction) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"invalid tile render pipeline descriptor"];
        }
        return NO;
    }
    MTLComputePipelineDescriptor *kernel = gm::native::mtl::tile_kernel_descriptor(descriptor);
    kernel.binaryArchives = nil;
    return [self addComputePipelineFunctionsWithDescriptor:kernel error:error];
}

- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                                               error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(13.0)) {
    if (error) *error = nil;
    GarnetDevice *dev = _device;
    gm::native::mtl::MeshArchiveRequest request;
    request.capture = true;
    NSError *cause = nil;
    GarnetNativeMeshRenderPipelineState *pso = nil;
    if (dev && [descriptor isKindOfClass:[MTLMeshRenderPipelineDescriptor class]]) {
        MTLMeshRenderPipelineDescriptor *copy = [descriptor copy];
        if ([copy respondsToSelector:@selector(setBinaryArchives:)])
            ((void (*)(id, SEL, id))objc_msgSend)(copy, @selector(setBinaryArchives:), nil);
        pso = [[GarnetNativeMeshRenderPipelineState alloc] initWithCore:_core
                                                                 device:dev
                                                             descriptor:copy
                                                                archive:&request
                                                                  error:&cause];
    }
    if (!pso || request.payload.empty()) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:cause.localizedDescription ?: @"mesh archive compile failed"];
        }
        return NO;
    }
    gm::native::ba::ArchiveEntry ae;
    ae.kind = gm::native::ba::ArchiveEntryKind::Mesh;
    ae.key = request.key;
    ae.payload = std::move(request.payload);

    std::lock_guard<std::mutex> lock(_mu);
    if (gm::native::ba::upsert_archive_entry(_container, std::move(ae)) != gm::native::CacheStatus::Ok) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"failed inserting mesh entry into binary archive"];
        }
        return NO;
    }
    return YES;
}

- (BOOL)addFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                          library:(id<MTLLibrary>)library
                            error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    GarnetDevice *dev = _device;
    if (!dev || !descriptor || !descriptor.name ||
        ![(id)library isKindOfClass:[GarnetNativeLibrary class]]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"addFunctionWithDescriptor: invalid descriptor or library"];
        }
        return NO;
    }
    auto *lib = static_cast<GarnetNativeLibrary *>(library);
    id fnObj = nil;
    NSError *ferr = nil;
    if (descriptor.constantValues) {
        fnObj = [lib newFunctionWithName:descriptor.name
                          constantValues:descriptor.constantValues
                                   error:&ferr];
    } else {
        fnObj = [lib newFunctionWithName:descriptor.name];
    }
    if (![fnObj isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:ferr.localizedDescription ?: @"function not found in library"];
        }
        return NO;
    }
    auto *fn = static_cast<GarnetNativeFunction *>(fnObj);
    if (fn.device != dev) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"function belongs to a different device"];
        }
        return NO;
    }

    gm::native::ba::ArchiveEnv env;
    if (![GarnetNativeBinaryArchive gmArchiveEnvForCore:_core outEnv:env error:error]) {
        return NO;
    }
    gm::native::Sha256Digest key;
    if (![GarnetNativeBinaryArchive gmBuildFunctionKeyForDescriptor:descriptor
                                                             baseFn:fn
                                                                env:env
                                                             outKey:key]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"failed computing canonical function archive key"];
        }
        return NO;
    }

    NSData *bc = [fn gmBitcodeData];
    NSString *entry = [fn gmEntryName];
    gm::native::ba::ArchiveFunctionPayload fpay;
    fpay.function_type = static_cast<uint32_t>(fn.functionType);
    fpay.entry_name = entry ? entry.UTF8String : "";
    if (bc && bc.length > 0) {
        const auto *bp = static_cast<const uint8_t *>(bc.bytes);
        fpay.bitcode_bytes.assign(bp, bp + bc.length);
    }
    copy_func_constants(fn, fpay.func_constants);

    gm::native::ba::ArchiveEntry ae;
    ae.kind = gm::native::ba::ArchiveEntryKind::Function;
    ae.key = key;
    gm::native::ba::encode_function_payload(fpay, ae.payload);

    std::lock_guard<std::mutex> lock(_mu);
    const auto ust = gm::native::ba::upsert_archive_entry(_container, std::move(ae));
    if (ust != gm::native::CacheStatus::Ok) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"failed inserting function entry into binary archive"];
        }
        return NO;
    }
    return YES;
}

/* The options only steer how Apple's archiver compiles; the entry stored is the same. */
- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                          options:(NSUInteger)options
                                            error:(NSError * _Nullable * _Nullable)error {
    (void)options;
    return [self addComputePipelineFunctionsWithDescriptor:descriptor error:error];
}
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                         options:(NSUInteger)options
                                           error:(NSError * _Nullable * _Nullable)error {
    (void)options;
    return [self addRenderPipelineFunctionsWithDescriptor:descriptor error:error];
}
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                             options:(NSUInteger)options
                                               error:(NSError * _Nullable * _Nullable)error {
    (void)options;
    return [self addTileRenderPipelineFunctionsWithDescriptor:descriptor error:error];
}
- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                                             options:(NSUInteger)options
                                               error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(13.0)) {
    (void)options;
    return [self addMeshRenderPipelineFunctionsWithDescriptor:descriptor error:error];
}
- (BOOL)addLibraryWithDescriptor:(id)descriptor error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    GarnetDevice *dev = _device;
    if (!dev || !descriptor || ![descriptor isKindOfClass:[MTLStitchedLibraryDescriptor class]]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"addLibraryWithDescriptor: invalid device or stitched library descriptor"];
        }
        return NO;
    }
    MTLStitchedLibraryDescriptor *plain = [static_cast<MTLStitchedLibraryDescriptor *>(descriptor) copy];
    if (!plain) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"addLibraryWithDescriptor: failed copying descriptor"];
        }
        return NO;
    }
    if (@available(macOS 15.0, *)) {
        if ([plain respondsToSelector:@selector(setOptions:)] &&
            [plain respondsToSelector:@selector(options)]) {
            plain.options &= ~MTLStitchedLibraryOptionFailOnBinaryArchiveMiss;
        }
        if ([plain respondsToSelector:@selector(setBinaryArchives:)]) {
            plain.binaryArchives = nil;
        }
    }
    NSError *stitchErr = nil;
    id stitchedObj = [(id<MTLDevice>)dev newLibraryWithStitchedDescriptor:plain error:&stitchErr];
    if (!stitchedObj || ![stitchedObj isKindOfClass:[GarnetNativeLibrary class]]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:stitchErr.localizedDescription ?: @"failed compiling stitched library for archive"];
        }
        return NO;
    }
    auto *stitchedLib = static_cast<GarnetNativeLibrary *>(stitchedObj);
    NSArray<NSString *> *fnNames = [stitchedLib functionNames];
    if (!fnNames || fnNames.count == 0) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"stitched library contains no functions to archive"];
        }
        return NO;
    }

    gm::native::ba::ArchiveEnv env;
    if (![GarnetNativeBinaryArchive gmArchiveEnvForCore:_core outEnv:env error:error]) {
        return NO;
    }

    std::vector<gm::native::ba::ArchiveEntry> staged;
    staged.reserve(static_cast<size_t>(fnNames.count));
    for (NSString *name in fnNames) {
        if (![name isKindOfClass:[NSString class]] || name.length == 0) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"stitched library contains invalid function name"];
            }
            return NO;
        }
        id fnObj = [stitchedLib newFunctionWithName:name];
        if (![fnObj isKindOfClass:[GarnetNativeFunction class]]) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:[NSString stringWithFormat:@"stitched function %@ not found", name]];
            }
            return NO;
        }
        auto *fn = static_cast<GarnetNativeFunction *>(fnObj);
        if (fn.device != dev) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"stitched function belongs to a different device"];
            }
            return NO;
        }
        MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
        fd.name = name;
        gm::native::Sha256Digest key;
        if (![GarnetNativeBinaryArchive gmBuildFunctionKeyForDescriptor:fd
                                                                 baseFn:fn
                                                                    env:env
                                                                 outKey:key]) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"failed computing canonical key for stitched function"];
            }
            return NO;
        }
        NSData *bc = [fn gmBitcodeData];
        NSString *entry = [fn gmEntryName];
        gm::native::ba::ArchiveFunctionPayload fpay;
        fpay.function_type = static_cast<uint32_t>(fn.functionType);
        fpay.entry_name = entry ? entry.UTF8String : "";
        if (bc && bc.length > 0) {
            const auto *bp = static_cast<const uint8_t *>(bc.bytes);
            fpay.bitcode_bytes.assign(bp, bp + bc.length);
        }
        copy_func_constants(fn, fpay.func_constants);

        gm::native::ba::ArchiveEntry ae;
        ae.kind = gm::native::ba::ArchiveEntryKind::Function;
        ae.key = key;
        gm::native::ba::encode_function_payload(fpay, ae.payload);
        staged.push_back(std::move(ae));
    }

    std::lock_guard<std::mutex> lock(_mu);
    size_t newKeys = 0u;
    for (const auto &ae : staged) {
        if (!gm::native::ba::find_archive_entry(_container, ae.kind, ae.key)) {
            ++newKeys;
        }
    }
    if (_container.entries.size() + newKeys > gm::native::ba::kGrbaV4MaxEntries) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"binary archive entry limit exceeded while adding stitched library"];
        }
        return NO;
    }
    for (auto &ae : staged) {
        if (gm::native::ba::upsert_archive_entry(_container, std::move(ae)) != gm::native::CacheStatus::Ok) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"failed inserting stitched function entry into binary archive"];
            }
            return NO;
        }
    }
    return YES;
}

- (BOOL)serializeToURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error {
    return [self serializeToURL:url options:0 error:error];
}

- (BOOL)serializeToURL:(NSURL *)url
               options:(NSUInteger)options
                 error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (options != 0) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"non-zero serializeToURL options are unsupported"];
        }
        return NO;
    }
    if (!url || ![url isFileURL] || !url.fileSystemRepresentation || !url.fileSystemRepresentation[0]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorInvalidFile
                              detail:@"serializeToURL: requires a valid local file URL"];
        }
        return NO;
    }
    std::vector<uint8_t> wire;
    std::string serr;
    {
        std::lock_guard<std::mutex> lock(_mu);
        if (gm::native::ba::serialize_grba_v4(_container, wire, &serr) != gm::native::CacheStatus::Ok) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:[NSString stringWithUTF8String:serr.c_str()]];
            }
            return NO;
        }
    }
    std::string werr;
    if (gm::native::ba::write_archive_file_atomic(url.fileSystemRepresentation, wire, nullptr, &werr) !=
        gm::native::CacheStatus::Ok) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorInvalidFile
                              detail:[NSString stringWithUTF8String:werr.c_str()]];
        }
        return NO;
    }
    return YES;
}

- (nullable NSData *)gmPipelinesScriptWithError:(NSError * _Nullable * _Nullable)error {
    NSMutableArray *pipelines = [NSMutableArray array];
    {
        std::lock_guard<std::mutex> lock(_mu);
        for (const auto &e : _container.entries) {
            NSMutableString *key = [NSMutableString string];
            for (uint8_t byte : e.key) [key appendFormat:@"%02x", byte];
            NSString *kind = e.kind == gm::native::ba::ArchiveEntryKind::Compute ? @"compute"
                             : e.kind == gm::native::ba::ArchiveEntryKind::Render ? @"render"
                             : e.kind == gm::native::ba::ArchiveEntryKind::Mesh ? @"mesh" : @"function";
            [pipelines addObject:@{ @"kind" : kind, @"key_sha256" : key, @"bytes" : @(e.payload.size()) }];
        }
    }
    return [NSJSONSerialization dataWithJSONObject:@{ @"format" : @"GRBA",
                                                      @"version" : @(gm::native::ba::kGrbaVersionV4),
                                                      @"pipelines" : pipelines }
                                           options:0
                                             error:error];
}

- (BOOL)gmLookupComputePayloadForKey:(const gm::native::Sha256Digest &)key
                          outPayload:(gm::native::ba::ArchiveComputePayload &)outPayload {
    std::lock_guard<std::mutex> lock(_mu);
    const auto *e = gm::native::ba::find_archive_entry(
        _container, gm::native::ba::ArchiveEntryKind::Compute, key);
    if (!e) {
        return NO;
    }
    return gm::native::ba::decode_compute_payload(
               e->payload.data(), e->payload.size(), outPayload)
               ? YES
               : NO;
}

- (BOOL)gmLookupRenderPayloadForKey:(const gm::native::Sha256Digest &)key
                         outPayload:(gm::native::ba::ArchiveRenderPayload &)outPayload {
    std::lock_guard<std::mutex> lock(_mu);
    const auto *e = gm::native::ba::find_archive_entry(
        _container, gm::native::ba::ArchiveEntryKind::Render, key);
    if (!e) {
        return NO;
    }
    return gm::native::ba::decode_render_payload(
               e->payload.data(), e->payload.size(), outPayload)
               ? YES
               : NO;
}

- (BOOL)gmLookupMeshPayloadForKey:(const gm::native::Sha256Digest &)key
                       outPayload:(std::vector<uint8_t> &)outPayload {
    std::lock_guard<std::mutex> lock(_mu);
    const auto *e = gm::native::ba::find_archive_entry(
        _container, gm::native::ba::ArchiveEntryKind::Mesh, key);
    if (!e) return NO;
    outPayload = e->payload;
    return YES;
}

- (BOOL)gmLookupFunctionPayloadForKey:(const gm::native::Sha256Digest &)key
                           outPayload:(gm::native::ba::ArchiveFunctionPayload &)outPayload {
    std::lock_guard<std::mutex> lock(_mu);
    const auto *e = gm::native::ba::find_archive_entry(
        _container, gm::native::ba::ArchiveEntryKind::Function, key);
    if (!e) {
        return NO;
    }
    return gm::native::ba::decode_function_payload(
               e->payload.data(), e->payload.size(), outPayload)
               ? YES
               : NO;
}

@end
