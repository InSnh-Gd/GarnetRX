/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_compiler.mm - Runtime MSL -> Apple AIR compiler bridge via
 * macOS built-in MTLCompilerService.xpc + real MTLFunctionConstantValues
 * specialization for pure-native GarnetMetal.bundle.
 */
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_dynlib.h"
#import "gm_native_objc_binary_archive.h"

#include "../garnet_msl_check.h"
#include "gm_native_mtl_apps_state.h"

#include "gm_air_metadata.h"
#include "gm_air_to_nir.h"
#include "gm_bitcode_reader.h"
#include "gm_mtlb_parser.h"

#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

/* Lock Apple MTLDataType numeric values against gm_native_mtl_apps_state.cpp. */
static_assert(static_cast<uint64_t>(MTLDataTypeFloat)  == 3ull,  "MTLDataTypeFloat");
static_assert(static_cast<uint64_t>(MTLDataTypeHalf)   == 16ull, "MTLDataTypeHalf");
static_assert(static_cast<uint64_t>(MTLDataTypeInt)    == 29ull, "MTLDataTypeInt");
static_assert(static_cast<uint64_t>(MTLDataTypeUInt)   == 33ull, "MTLDataTypeUInt");
static_assert(static_cast<uint64_t>(MTLDataTypeShort)  == 37ull, "MTLDataTypeShort");
static_assert(static_cast<uint64_t>(MTLDataTypeUShort) == 41ull, "MTLDataTypeUShort");
static_assert(static_cast<uint64_t>(MTLDataTypeChar)   == 45ull, "MTLDataTypeChar");
static_assert(static_cast<uint64_t>(MTLDataTypeUChar)  == 49ull, "MTLDataTypeUChar");
static_assert(static_cast<uint64_t>(MTLDataTypeBool)   == 53ull, "MTLDataTypeBool");
static_assert(static_cast<uint64_t>(MTLDataTypeLong)   == 81ull, "MTLDataTypeLong");
static_assert(static_cast<uint64_t>(MTLDataTypeULong)  == 85ull, "MTLDataTypeULong");
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
static_assert(static_cast<uint64_t>(MTLDataTypeBFloat) == 121ull, "MTLDataTypeBFloat");
#pragma clang diagnostic pop

namespace {

static uint64_t host_feature_profile(id, SEL) {
    /* Matches main's GarnetDevice featureProfile (macOS mac2 family profile). */
    return 10000ull;
}

static const void *host_target_device_info(id, SEL) {
    struct TargetInfo {
        uint64_t gen;
        uint32_t ver;
        uint32_t pad;
        const char *name;
    };
    static const TargetInfo kInfo = {2ull, 0u, 0u, "amdgpu_gfx12"};
    return &kInfo;
}

static id host_name(id, SEL) {
    return @"GarnetMslCompilerHost";
}

static id host_plugin_data(id, SEL) {
    return nil;
}

static BOOL host_supports_family(id, SEL, NSInteger fam) {
    /* Used solely by Apple's MTLCompilerService frontend feature gating.
     * 5001 == MTLGPUFamilyMetal3 (macOS 13+). */
    return (fam == 5001 || fam == MTLGPUFamilyMac2 || fam == 1001 || fam == 1002);
}

static id get_or_create_compiler_instance(id hostSelf) {
    static id sComp = nil;
    static std::once_flag sOnce;
    std::call_once(sOnce, [&]() {
        Class compCls = NSClassFromString(@"MTLCompiler");
        SEL initSel = sel_registerName(
            "initWithTargetData:cacheUUID:pluginPath:device:compilerFlags:");
        if (!compCls || ![compCls instancesRespondToSelector:initSel]) {
            return;
        }
        uint8_t uuid[32] = {};
        /* Deterministic cache UUID tagged for Garnet pure-native AIR frontend. */
        static constexpr const char kTag[] = "GarnetPureNativeAIR-GFX12-v1";
        std::memcpy(uuid, kTag, std::min<size_t>(sizeof(kTag) - 1u, sizeof(uuid)));
        typedef id (*InitFn)(id, SEL, id, const void *, id, id, uint64_t);
        sComp = ((InitFn)objc_msgSend)(
            [compCls alloc], initSel,
            @"air64_v28-apple-macosx26.0.0", uuid, @"", hostSelf, 0ull);
    });
    return sComp;
}

static id host_compiler(id self, SEL) {
    return get_or_create_compiler_instance(self);
}

static id get_or_create_msl_compiler_host(NSError * _Nullable * _Nullable error) {
    static id sHost = nil;
    static std::mutex sInitMutex;
    std::lock_guard<std::mutex> lock(sInitMutex);
    if (sHost) {
        return sHost;
    }

    Class ioDevCls = NSClassFromString(@"MTLIOAccelDevice");
    if (!ioDevCls) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"MTLIOAccelDevice unavailable for MTLCompilerService host");
        }
        return nil;
    }

    static const char *kHostClassName = "GarnetPureNativeMslCompilerHost";
    Class hostCls = objc_getClass(kHostClassName);
    if (!hostCls) {
        hostCls = objc_allocateClassPair(ioDevCls, kHostClassName, 0);
        if (!hostCls) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, @"failed to register internal MTLCompilerService host class");
            }
            return nil;
        }
        class_addMethod(hostCls, sel_registerName("featureProfile"),
                        (IMP)host_feature_profile, "Q@:");
        class_addMethod(hostCls, sel_registerName("targetDeviceInfo"),
                        (IMP)host_target_device_info, "r^v@:");
        class_addMethod(hostCls, sel_registerName("compiler"),
                        (IMP)host_compiler, "@@:");
        class_addMethod(hostCls, sel_registerName("name"),
                        (IMP)host_name, "@@:");
        class_addMethod(hostCls, sel_registerName("pluginData"),
                        (IMP)host_plugin_data, "@@:");
        class_addMethod(hostCls, sel_registerName("supportsFamily:"),
                        (IMP)host_supports_family, "c@:q");
        objc_registerClassPair(hostCls);
    }

    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("GarnetAccelerator"));
    if (!svc) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"GarnetAccelerator IORegistry service not found for MSL compilation");
        }
        return nil;
    }

    SEL initPortSel = sel_registerName("initWithAcceleratorPort:");
    typedef id (*InitPortFn)(id, SEL, uint32_t);
    sHost = ((InitPortFn)objc_msgSend)([hostCls alloc], initPortSel, svc);
    IOObjectRelease(svc);

    if (!sHost) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"failed to initialize MTLCompilerService host with GarnetAccelerator port");
        }
        return nil;
    }
    return sHost;
}

/*
 * System frameworks ask a device for limits and capabilities through accessors that only Metal's own
 * base class has. This class does not derive from it, so such plain value queries go to the internal
 * host device, which Metal fills with the same data. Anything that returns objects stays unknown.
 */
static bool is_host_value_query(SEL sel) {
    Class host = NSClassFromString(@"MTLIOAccelDevice");
    Method m = host ? class_getInstanceMethod(host, sel) : nullptr;
    if (!m || class_getInstanceMethod(NSObject.class, sel)) return false;
    char ret[8] = {};
    method_getReturnType(m, ret, sizeof(ret));
    return std::strchr("cCsSiIlLqQfdB{", ret[0]) != nullptr || std::strncmp(ret, "r^", 2) == 0;
}

static NSData * _Nullable extract_air_data_from_apple_library(id appleLib) {
    if (!appleLib) {
        return nil;
    }
    /* Prefer full MTLB archive (contains all functions + metadata + AIR bitcode). */
    SEL libContentsSel = sel_registerName("libraryDataContents");
    if ([appleLib respondsToSelector:libContentsSel]) {
        id val = ((id (*)(id, SEL))objc_msgSend)(appleLib, libContentsSel);
        if ([val isKindOfClass:[NSData class]] && [(NSData *)val length] >= 4u) {
            return [static_cast<NSData *>(val) copy];
        }
    }
    SEL bitcodeSel = sel_registerName("bitcodeData");
    if ([appleLib respondsToSelector:bitcodeSel]) {
        id val = ((id (*)(id, SEL))objc_msgSend)(appleLib, bitcodeSel);
        if ([val isKindOfClass:[NSData class]] && [(NSData *)val length] >= 4u) {
            return [static_cast<NSData *>(val) copy];
        }
    }
    return nil;
}

static std::mutex g_mslCacheMutex;
static std::unordered_map<uint64_t, NSData *> g_mslCache;

static bool extract_function_constants_from_obj(
    id constantValues,
    const gm::air::AirModule &mod,
    std::vector<gm::native::NativeFuncConstBinding> &outBindings,
    NSError * _Nullable * _Nullable error) {
    outBindings.clear();

    std::vector<gm::native::mtl::AirFuncConstDecl> decls;
    decls.reserve(mod.func_constants.size());
    for (const auto &fc : mod.func_constants) {
        gm::native::mtl::AirFuncConstDecl d;
        d.index = fc.index;
        d.name = fc.user_name;
        d.required = fc.required;
        decls.push_back(std::move(d));
    }

    std::vector<gm::native::mtl::FuncConstValue> vals;
    if (constantValues) {
        SEL idxSel = sel_registerName("newIndexedConstantArray");
        SEL nomSel = sel_registerName("newNamedConstantArray");
        SEL indexPropSel = sel_registerName("index");
        SEL namePropSel = sel_registerName("name");
        SEL typePropSel = sel_registerName("dataType");
        SEL dataPropSel = sel_registerName("data");

        if ([constantValues respondsToSelector:idxSel]) {
            id idxArr = ((id (*)(id, SEL))objc_msgSend)(constantValues, idxSel);
            if ([idxArr isKindOfClass:[NSArray class]]) {
                for (id item in static_cast<NSArray *>(idxArr)) {
                    if (![item respondsToSelector:indexPropSel] ||
                        ![item respondsToSelector:typePropSel] ||
                        ![item respondsToSelector:dataPropSel]) {
                        continue;
                    }
                    const NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(item, indexPropSel);
                    const NSUInteger dt = ((NSUInteger (*)(id, SEL))objc_msgSend)(item, typePropSel);
                    const void *ptr = ((const void *(*)(id, SEL))objc_msgSend)(item, dataPropSel);
                    uint32_t airType = 0u, sz = 0u;
                    if (!ptr || !gm::native::mtl::mtl_data_type_to_air_fc(
                                    static_cast<uint64_t>(dt), airType, sz)) {
                        if (error) {
                            *error = gm::native::mtl::make_native_objc_error(
                                5, [NSString stringWithFormat:
                                        @"unsupported function constant dataType=%lu at index=%lu",
                                        (unsigned long)dt, (unsigned long)idx]);
                        }
                        return false;
                    }
                    gm::native::mtl::FuncConstValue v{};
                    v.index = static_cast<uint32_t>(idx);
                    v.air_type = airType;
                    v.size = sz;
                    std::memcpy(v.data, ptr, sz);
                    vals.push_back(v);
                }
            }
        }

        if ([constantValues respondsToSelector:nomSel]) {
            id nomArr = ((id (*)(id, SEL))objc_msgSend)(constantValues, nomSel);
            if ([nomArr isKindOfClass:[NSArray class]]) {
                for (id item in static_cast<NSArray *>(nomArr)) {
                    if (![item respondsToSelector:namePropSel] ||
                        ![item respondsToSelector:typePropSel] ||
                        ![item respondsToSelector:dataPropSel]) {
                        continue;
                    }
                    id nsName = ((id (*)(id, SEL))objc_msgSend)(item, namePropSel);
                    if (![nsName isKindOfClass:[NSString class]]) {
                        continue;
                    }
                    const char *cname = static_cast<NSString *>(nsName).UTF8String;
                    uint32_t resolvedIdx = 0u;
                    if (!cname || !gm::native::mtl::resolve_named_func_constant_index(
                                      decls, cname, resolvedIdx)) {
                        if (error) {
                            *error = gm::native::mtl::make_native_objc_error(
                                5, [NSString stringWithFormat:
                                        @"unknown named function constant '%@'", nsName]);
                        }
                        return false;
                    }
                    const NSUInteger dt = ((NSUInteger (*)(id, SEL))objc_msgSend)(item, typePropSel);
                    const void *ptr = ((const void *(*)(id, SEL))objc_msgSend)(item, dataPropSel);
                    uint32_t airType = 0u, sz = 0u;
                    if (!ptr || !gm::native::mtl::mtl_data_type_to_air_fc(
                                    static_cast<uint64_t>(dt), airType, sz)) {
                        if (error) {
                            *error = gm::native::mtl::make_native_objc_error(
                                5, [NSString stringWithFormat:
                                        @"unsupported named function constant '%@' dataType=%lu",
                                        nsName, (unsigned long)dt]);
                        }
                        return false;
                    }
                    gm::native::mtl::FuncConstValue v{};
                    v.index = resolvedIdx;
                    v.air_type = airType;
                    v.size = sz;
                    std::memcpy(v.data, ptr, sz);
                    vals.push_back(v);
                }
            }
        }
    }

    std::string valErr;
    if (!gm::native::mtl::finalize_and_validate_func_constants(decls, vals, valErr)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithUTF8String:valErr.c_str()]);
        }
        return false;
    }

    outBindings.reserve(vals.size());
    for (const auto &v : vals) {
        gm::native::NativeFuncConstBinding b{};
        b.index = v.index;
        b.type = v.air_type;
        b.size = v.size;
        std::memcpy(b.data, v.data, std::min<size_t>(v.size, sizeof(b.data)));
        outBindings.push_back(b);
    }
    return true;
}

} // namespace

namespace gm::native::mtl {

id msl_compiler_host(NSError * _Nullable * _Nullable error) {
    return get_or_create_msl_compiler_host(error);
}

BOOL compile_msl_source_to_mtlb(NSString *source,
                                id _Nullable options,
                                NSData * _Nullable * _Nonnull outData,
                                NSError * _Nullable * _Nullable error) {
    *outData = nil;
    if (!source || source.length == 0) {
        if (error) {
            *error = make_native_objc_error(5, @"MSL source string is nil or empty");
        }
        return NO;
    }

    uint64_t langVer = 0ull;
    bool fastMath = true;
    bool isDynlib = false;
    bool hasCustomLibs = false;
    MTLCompileOptions *compileOpts = nil;
    if (options && [options isKindOfClass:[MTLCompileOptions class]]) {
        compileOpts = static_cast<MTLCompileOptions *>(options);
        langVer = static_cast<uint64_t>(compileOpts.languageVersion);
        fastMath = compileOpts.fastMathEnabled ? true : false;
        isDynlib = (compileOpts.libraryType == MTLLibraryTypeDynamic);
        hasCustomLibs = (compileOpts.libraries.count > 0);
    }

    const uint64_t key = hash_msl_source_key(
        std::string(source.UTF8String ?: ""), langVer, fastMath);
    if (!isDynlib && !hasCustomLibs) {
        std::lock_guard<std::mutex> lock(g_mslCacheMutex);
        auto it = g_mslCache.find(key);
        if (it != g_mslCache.end() && it->second) {
            *outData = it->second;
            return YES;
        }
    }

    id host = get_or_create_msl_compiler_host(error);
    if (!host) {
        return NO;
    }

    NSError *compErr = nil;
    id appleLib = nil;
    if (!compileOpts) {
        compileOpts = [[MTLCompileOptions alloc] init];
    }
    @try {
        appleLib = [host newLibraryWithSource:source options:compileOpts error:&compErr];
    } @catch (NSException *ex) {
        if (error) {
            *error = make_native_objc_error(
                3, [NSString stringWithFormat:@"MTLCompilerService exception: %@ (%@)",
                                              ex.name, ex.reason]);
        }
        return NO;
    }

    if (!appleLib) {
        if (error) {
            *error = compErr ?: make_native_objc_error(3, @"MSL compilation failed");
        }
        return NO;
    }

    NSData *airData = extract_air_data_from_apple_library(appleLib);
    if (!airData || airData.length == 0) {
        if (error) {
            *error = make_native_objc_error(
                3, @"MTLCompilerService returned library without AIR/MTLB bitcode data");
        }
        return NO;
    }

    if (!isDynlib && !hasCustomLibs) {
        std::lock_guard<std::mutex> lock(g_mslCacheMutex);
        g_mslCache[key] = airData;
    }
    *outData = airData;
    return YES;
}

} // namespace gm::native::mtl

/* -------------------------------------------------------------------------
 * GarnetDevice (GarnetM5Compiler)
 * ------------------------------------------------------------------------- */

@implementation GarnetDevice (GarnetM5Compiler)
- (BOOL)respondsToSelector:(SEL)sel {
    return [super respondsToSelector:sel] || is_host_value_query(sel);
}
- (id)forwardingTargetForSelector:(SEL)sel {
    return is_host_value_query(sel) ? get_or_create_msl_compiler_host(nil) : nil;
}

- (nullable instancetype)init {
    return [self initLiveWithError:nil];
}

- (nullable instancetype)initWithAcceleratorPort:(uint32_t)port {
    (void)port;
    return [self initLiveWithError:nil];
}

- (nullable id)gmCompileLibraryWithSource:(NSString *)source
                                  options:(nullable id)options
                                    error:(NSError * _Nullable * _Nullable)error {
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                2, @"GarnetDevice is not initialized");
        }
        return nil;
    }

    MTLCompileOptions *compileOpts =
        (options && [options isKindOfClass:[MTLCompileOptions class]])
            ? static_cast<MTLCompileOptions *>(options)
            : nil;
    if (compileOpts && compileOpts.libraries.count > 0) {
        if (!gm::native::dynlib::native_dynlib_ready(
                gm::native::mtl::is_current_process_window_server(),
                std::getenv("GARNET_NATIVE_DYNLIB"))) {
            if (error) {
                *error = [GarnetNativeDynamicLibrary
                    gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorUnsupported)
                           detail:@"MTLCompileOptions.libraries disabled (set GARNET_NATIVE_DYNLIB=1)"];
            }
            return nil;
        }
        for (id dep in compileOpts.libraries) {
            if (![dep isKindOfClass:[GarnetNativeDynamicLibrary class]] ||
                [(GarnetNativeDynamicLibrary *)dep device] != self) {
                if (error) {
                    *error = [GarnetNativeDynamicLibrary
                        gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                               detail:@"MTLCompileOptions.libraries must contain GarnetNativeDynamicLibrary on this device"];
                }
                return nil;
            }
        }
    }

    if (gm_msl_has_invalid_rog_index(source.UTF8String)) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                     userInfo:@{NSLocalizedDescriptionKey :
                                                    @"raster_order_group index must be less than 8"}];
        }
        return nil;
    }

    NSData *airData = nil;
    if (!gm::native::mtl::compile_msl_source_to_mtlb(source, options, &airData, error) ||
        !airData) {
        return nil;
    }

    GarnetNativeLibrary *lib = [[GarnetNativeLibrary alloc] initWithCore:core
                                                                  device:self
                                                                    data:airData
                                                                   error:error];
    if (lib && compileOpts) {
        [lib gmSetLibraryType:static_cast<NSInteger>(compileOpts.libraryType)];
        [lib gmSetInstallName:compileOpts.installName];
    }
    return lib;
}

- (void)newLibraryWithSource:(NSString *)source
                     options:(nullable id)options
           completionHandler:(void (^)(id _Nullable library, NSError * _Nullable error))completionHandler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id lib = [self newLibraryWithSource:source options:options error:&err];
        if (completionHandler) {
            completionHandler(lib, err);
        }
    });
}

- (nullable id)newBufferWithBytesNoCopy:(void *)pointer
                                 length:(NSUInteger)length
                                options:(MTLResourceOptions)options
                            deallocator:(void (^ _Nullable)(void *pointer, NSUInteger length))deallocator {
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        return nil;
    }
    return [[GarnetNativeBuffer alloc] initWithCore:core
                                             device:self
                                        bytesNoCopy:pointer
                                             length:length
                                            options:options
                                        deallocator:deallocator
                                              error:nil];
}

- (BOOL)supportsMac2 {
    /* 2002 == MTLGPUFamilyMac2; delegates to supportsFamily: for zero drift. */
    return [self supportsFamily:static_cast<MTLGPUFamily>(2002)];
}

- (BOOL)supportsMetal3 {
    /* 5001 == MTLGPUFamilyMetal3 (macOS 13+); delegates to supportsFamily: for zero drift. */
    return [self supportsFamily:static_cast<MTLGPUFamily>(5001)];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeLibrary (GarnetM5Compiler)
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeLibrary (GarnetM5Compiler)

- (nullable id)newFunctionWithName:(NSString *)name
                    constantValues:(id)constantValues
                             error:(NSError * _Nullable * _Nullable)error {
    id baseObj = [self newFunctionWithName:name];
    if (!baseObj || ![baseObj isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"function '%@' not found in library", name ?: @""]);
        }
        return nil;
    }
    GarnetNativeFunction *baseFn = static_cast<GarnetNativeFunction *>(baseObj);
    NSData *bc = [baseFn gmBitcodeData];
    if (!bc || bc.length == 0) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(3, @"function missing AIR bitcode");
        }
        return nil;
    }

    const uint8_t *rawBc = nullptr;
    size_t rawSize = 0u;
    std::string airErr;
    gm::air::AirModule mod;
    if (!gm::air::unwrap_bitcode(static_cast<const uint8_t *>(bc.bytes),
                                 static_cast<size_t>(bc.length), rawBc, rawSize, airErr) ||
        !gm::air::parse_air_bitcode(rawBc, rawSize, mod, airErr) ||
        !gm::air::parse_air_metadata(mod, airErr)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithFormat:@"AIR metadata parse failed: %s", airErr.c_str()]);
        }
        return nil;
    }

    std::vector<gm::native::NativeFuncConstBinding> bindings;
    if (!extract_function_constants_from_obj(constantValues, mod, bindings, error)) {
        return nil;
    }

    std::vector<gm::native::mtl::FuncConstValue> hashVals;
    hashVals.reserve(bindings.size());
    for (const auto &b : bindings) {
        gm::native::mtl::FuncConstValue v{};
        v.index = b.index;
        v.air_type = b.type;
        v.size = b.size;
        std::memcpy(v.data, b.data, std::min<size_t>(b.size, sizeof(v.data)));
        hashVals.push_back(v);
    }
    const uint64_t fcHash = gm::native::mtl::compute_func_constants_hash(hashVals);

    uint32_t wg[3] = {0u, 0u, 0u};
    [baseFn gmCopyReqdWGSize:wg];
    GarnetNativeFunction *specFn =
        [[GarnetNativeFunction alloc] initWithCore:[baseFn gmCore]
                                            device:baseFn.device
                                              name:baseFn.name
                                         entryName:[baseFn gmEntryName]
                                      functionType:baseFn.functionType
                                       bitcodeData:bc
                                       reqdWGSize0:wg[0]
                                       reqdWGSize1:wg[1]
                                       reqdWGSize2:wg[2]
                              maxTotalThreadsPerTG:[baseFn gmMaxTotalThreadsPerTG]
                               requiresSimdgroup32:[baseFn gmRequiresSimdgroup32]];
    specFn.gmComputeResources = baseFn.gmComputeResources;
    specFn.reflectionData = baseFn.reflectionData;
    specFn.gmLibraryData = baseFn.gmLibraryData;
    if (bindings.empty()) specFn.gmMatmulGrid = baseFn.gmMatmulGrid;
    [specFn gmSetPatchType:baseFn.patchType controlPointCount:baseFn.patchControlPointCount];
    [specFn gmSetFuncConstants:bindings hash:fcHash];
    return specFn;
}

- (nullable id)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                   error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!descriptor || !descriptor.name) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newFunctionWithDescriptor: requires a descriptor with a name");
        }
        return nil;
    }
    id fnObj = nil;
    NSError *specErr = nil;
    if (descriptor.constantValues) {
        fnObj = [self newFunctionWithName:descriptor.name
                           constantValues:descriptor.constantValues
                                    error:&specErr];
    } else {
        fnObj = [self newFunctionWithName:descriptor.name];
        if (!fnObj) {
            specErr = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"function '%@' not found in library",
                                              descriptor.name ?: @""]);
        }
    }
    if (![fnObj isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) *error = specErr;
        return nil;
    }
    auto *fn = static_cast<GarnetNativeFunction *>(fnObj);
    if (descriptor.binaryArchives.count > 0 && fn.device) {
        auto core = [fn gmCore];
        gm::native::ba::ArchiveEnv env;
        if ([GarnetNativeBinaryArchive gmArchiveEnvForCore:core outEnv:env error:nil]) {
            gm::native::Sha256Digest key;
            if ([GarnetNativeBinaryArchive gmBuildFunctionKeyForDescriptor:descriptor
                                                                    baseFn:fn
                                                                       env:env
                                                                    outKey:key]) {
                for (id archObj in descriptor.binaryArchives) {
                    if (![archObj isKindOfClass:[GarnetNativeBinaryArchive class]]) {
                        continue;
                    }
                    auto *arch = static_cast<GarnetNativeBinaryArchive *>(archObj);
                    if (arch.device != fn.device) {
                        continue;
                    }
                    gm::native::ba::ArchiveFunctionPayload fp;
                    if ([arch gmLookupFunctionPayloadForKey:key outPayload:fp]) {
                        return fn;
                    }
                }
            }
        }
    }
    return fn;
}

- (void)newFunctionWithName:(NSString *)name
             constantValues:(id)constantValues
          completionHandler:(void (^)(id _Nullable function, NSError * _Nullable error))completionHandler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id fn = [self newFunctionWithName:name constantValues:constantValues error:&err];
        if (completionHandler) {
            completionHandler(fn, err);
        }
    });
}

@end
