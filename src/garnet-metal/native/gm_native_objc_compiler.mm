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

#include "nm_air_metadata.h"
#include "nm_air_to_nir.h"
#include "nm_bitcode_reader.h"
#include "nm_mtlb_parser.h"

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
    return (fam == 5001 || fam == MTLGPUFamilyMac1 || fam == MTLGPUFamilyMac2 || fam == 1001 || fam == 1002 ||
            (fam >= MTLGPUFamilyCommon1 && fam <= MTLGPUFamilyCommon3));
}

/* Metal fills its limits table from the legacy macOS feature sets, so without them every limit is 0. */
static BOOL host_supports_feature_set(id, SEL, NSUInteger set) { return set >= 10000u && set <= 10005u; }

/* Reflection only: a backend request would send this machine's compiler service work it cannot do. */
static id host_compiler(id, SEL) { return gm::native::mtl::reflection_compiler(); }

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
        for (const char *name : {"supportsFeatureSet:", "deviceSupportsFeatureSet:"})
            class_addMethod(hostCls, sel_registerName(name), (IMP)host_supports_feature_set, "c@:Q");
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
    /* Metal fills these tables lazily on a normal device; the forwarded queries need them now. */
    for (const char *name : {"initGPUFamilySupport", "initLimits", "initFeatureQueries"}) {
        SEL sel = sel_registerName(name);
        if ([sHost respondsToSelector:sel]) ((void (*)(id, SEL))objc_msgSend)(sHost, sel);
    }
    return sHost;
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

static uint64_t compile_option_uint(id options, SEL selector) {
    if (!options || ![options respondsToSelector:selector]) return 0u;
    return static_cast<uint64_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(options, selector));
}

static std::string msl_source_cache_key(NSString *source, MTLCompileOptions *options) {
    gm::native::Sha256 h;
    static constexpr char kDomain[] = "GARNET-MSL-SOURCE-V2";
    h.update(kDomain, sizeof(kDomain) - 1u);
    h.update_len_str(std::string(source.UTF8String ?: ""));

    const uint64_t languageVersion = options ? static_cast<uint64_t>(options.languageVersion) : 0u;
    const bool fastMath = !options || options.fastMathEnabled;
    h.update_u64(languageVersion);
    h.update_u32(fastMath ? 1u : 0u);

    NSDictionary *macros = options ? options.preprocessorMacros : nil;
    std::vector<std::pair<std::string, std::string>> macroPairs;
    for (NSString *name in macros) {
        id value = macros[name];
        const std::string key = name.UTF8String ?: "";
        const std::string text = [value isKindOfClass:[NSString class]]
                                     ? std::string(static_cast<NSString *>(value).UTF8String ?: "")
                                     : std::string([value description].UTF8String ?: "");
        macroPairs.emplace_back(key, text);
    }
    std::sort(macroPairs.begin(), macroPairs.end());
    h.update_u32(static_cast<uint32_t>(macroPairs.size()));
    for (const auto &macro : macroPairs) {
        h.update_len_str(macro.first);
        h.update_len_str(macro.second);
    }

    h.update_u64(compile_option_uint(options, @selector(mathMode)));
    h.update_u64(compile_option_uint(options, @selector(optimizationLevel)));
    h.update_u64(compile_option_uint(options, @selector(preserveInvariance)));
    h.update_u64(compile_option_uint(options, sel_registerName("sourceLanguage")));
    SEL addArgsSel = sel_registerName("additionalCompilerArguments");
    if (options && [options respondsToSelector:addArgsSel]) {
        id addArgs = ((id (*)(id, SEL))objc_msgSend)(options, addArgsSel);
        h.update_len_str([addArgs isKindOfClass:[NSString class]]
                             ? std::string(static_cast<NSString *>(addArgs).UTF8String ?: "")
                             : std::string());
    } else {
        h.update_len_str(std::string());
    }
    h.update_u64(options ? static_cast<uint64_t>(options.libraryType) : 0u);
    h.update_len_str(options && options.installName
                         ? std::string(options.installName.UTF8String ?: "")
                         : std::string());
    h.update_u64(compile_option_uint(options, @selector(maxTotalThreadsPerThreadgroup)));

    std::vector<std::string> libraries;
    if (options) {
        for (id library in options.libraries) {
            if ([library respondsToSelector:@selector(installName)]) {
                NSString *installName = [library performSelector:@selector(installName)];
                libraries.emplace_back(installName.UTF8String ?: "");
            } else {
                libraries.emplace_back([library description].UTF8String ?: "");
            }
        }
    }
    std::sort(libraries.begin(), libraries.end());
    h.update_u32(static_cast<uint32_t>(libraries.size()));
    for (const std::string &library : libraries) h.update_len_str(library);
    return gm::native::Sha256::to_hex(h.finish());
}

static std::mutex g_mslCacheMutex;
static std::unordered_map<std::string, NSData *> g_mslCache;

static bool extract_function_constants_from_obj(
    id constantValues,
    const nm::air::AirModule &mod,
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
        /* ARC does not know that these own their result: without the attribute every array leaks. */
        typedef id (*NewArray)(id, SEL) __attribute__((ns_returns_retained));
        SEL idxSel = sel_registerName("newIndexedConstantArray");
        SEL nomSel = sel_registerName("newNamedConstantArray");
        SEL indexPropSel = sel_registerName("index");
        SEL namePropSel = sel_registerName("name");
        SEL typePropSel = sel_registerName("dataType");
        SEL dataPropSel = sel_registerName("data");

        if ([constantValues respondsToSelector:idxSel]) {
            id idxArr = ((NewArray)objc_msgSend)(constantValues, idxSel);
            if ([idxArr isKindOfClass:[NSArray class]]) {
                for (id item in static_cast<NSArray *>(idxArr)) {
                    if (![item respondsToSelector:indexPropSel] ||
                        ![item respondsToSelector:typePropSel] ||
                        ![item respondsToSelector:dataPropSel]) {
                        continue;
                    }
                    const NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(item, indexPropSel);
                    if (idx > UINT32_MAX ||
                        !gm::native::mtl::is_declared_func_constant_index(
                            decls, static_cast<uint32_t>(idx))) {
                        continue;
                    }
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
            id nomArr = ((NewArray)objc_msgSend)(constantValues, nomSel);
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
                        /* Metal ignores extra function constants not declared by the target function. */
                        continue;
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

    bool isDynlib = false;
    bool hasCustomLibs = false;
    MTLCompileOptions *compileOpts = nil;
    if (options && [options isKindOfClass:[MTLCompileOptions class]]) {
        compileOpts = static_cast<MTLCompileOptions *>(options);
        isDynlib = (compileOpts.libraryType == MTLLibraryTypeDynamic);
        hasCustomLibs = (compileOpts.libraries.count > 0);
    }

    const std::string key = msl_source_cache_key(source, compileOpts);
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
        if (g_mslCache.size() >= 256u) {
            g_mslCache.clear();
        }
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
/* What Metal's own compiler client asks the device for. */
- (uint64_t)featureProfile { return host_feature_profile(self, _cmd); }
- (const void *)targetDeviceInfo { return host_target_device_info(self, _cmd); }

- (nullable instancetype)init {
    return [self initLiveWithError:nil];
}

- (nullable instancetype)initWithAcceleratorPort:(uint32_t)port {
    return [self initWithAcceleratorPort:port error:nil];
}

- (nullable id)gmCompileLibraryWithSource:(NSString *)source
                                  options:(nullable id)options
                                    error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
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
                           detail:@"MTLCompileOptions.libraries unavailable here (GARNET_NATIVE_DYNLIB=0 disables them)"];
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
    if (error) *error = nil;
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
    nm::air::AirModule mod;
    if (!nm::air::unwrap_bitcode(static_cast<const uint8_t *>(bc.bytes),
                                 static_cast<size_t>(bc.length), rawBc, rawSize, airErr) ||
        !nm::air::parse_air_bitcode(rawBc, rawSize, mod, airErr) ||
        !nm::air::parse_air_metadata(mod, airErr)) {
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
    MTLFunctionDescriptor *specialization = [MTLFunctionDescriptor functionDescriptor];
    specialization.name = name;
    specialization.constantValues = constantValues;
    specFn.gmSpecialization = specialization;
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
    if (descriptor.constantValues || descriptor.specializedName.length) {
        fnObj = [self newFunctionWithName:descriptor.name
                           constantValues:descriptor.constantValues ?: [MTLFunctionConstantValues new]
                                    error:&specErr];
        if (descriptor.specializedName.length)
            [static_cast<GarnetNativeFunction *>(fnObj) gmSetSpecializedName:descriptor.specializedName];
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
