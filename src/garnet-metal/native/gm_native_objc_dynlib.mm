/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_dynlib.mm - Pure-native MTLDynamicLibrary implementation.
 * Zero Vulkan / zero SPIR-V / zero mmap.
 */
#import "gm_native_objc_log.h"
#import "gm_native_objc_dynlib.h"

#include "gm_air_to_nir.h"
#include "gm_mtlb_parser.h"
#include "gm_native_mtl_state.h"

namespace {

NSInteger dynlib_error_code(gm::native::dynlib::DynlibStatus st) {
    switch (st) {
    case gm::native::dynlib::DynlibStatus::MissingSymbol:
    case gm::native::dynlib::DynlibStatus::AmbiguousSymbol:
        return static_cast<NSInteger>(MTLDynamicLibraryErrorUnresolvedInstallName);
    case gm::native::dynlib::DynlibStatus::IoError:
        return static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile);
    default:
        return static_cast<NSInteger>(MTLDynamicLibraryErrorCompilationFailure);
    }
}

} // namespace

@implementation GarnetNativeDynamicLibrary {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm::native::dynlib::DynlibContainer _container;
}

+ (NSError *)gmDynlibError:(NSInteger)code detail:(NSString *)detail {
    return [NSError errorWithDomain:MTLDynamicLibraryDomain
                               code:code
                           userInfo:@{NSLocalizedDescriptionKey : detail ?: @"dynamic library error"}];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                              library:(id)library
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    self = [super init];
    if (!self) return nil;
    if (!gm::native::dynlib::native_dynlib_ready(
            gm::native::mtl::is_current_process_window_server(),
            std::getenv("GARNET_NATIVE_DYNLIB"))) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorUnsupported)
                       detail:@"MTLDynamicLibrary unavailable here (GARNET_NATIVE_DYNLIB=0 disables it)"];
        }
        return nil;
    }
    if (!core || !device || ![library isKindOfClass:[GarnetNativeLibrary class]]) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                       detail:@"expected a GarnetNativeLibrary on this device"];
        }
        return nil;
    }
    auto *glib = static_cast<GarnetNativeLibrary *>(library);
    if (glib.device != device) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                       detail:@"library belongs to a different device"];
        }
        return nil;
    }
    if ([glib gmLibraryType] != MTLLibraryTypeDynamic) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorCompilationFailure)
                       detail:@"source MTLLibrary was not compiled with MTLLibraryTypeDynamic"];
        }
        return nil;
    }
    NSString *iname = [glib gmInstallName];
    std::string err;
    std::string inameStr(iname ? (iname.UTF8String ?: "") : "");
    if (!gm::native::dynlib::validate_install_name(inameStr, err)) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                       detail:@(err.c_str())];
        }
        return nil;
    }
    NSArray<NSString *> *fnNames = glib.functionNames;
    if (!fnNames || fnNames.count == 0) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorCompilationFailure)
                       detail:@"dynamic library exports no functions"];
        }
        return nil;
    }
    NSData *bc = [glib gmBitcodeData];
    if (!bc || bc.length == 0) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                       detail:@"dynamic library missing AIR/MTLB payload"];
        }
        return nil;
    }

    _container.install_name = std::move(inameStr);
    _container.symbols.reserve(fnNames.count);
    for (NSString *fn in fnNames) {
        if (fn.UTF8String && fn.length > 0) {
            _container.symbols.emplace_back(fn.UTF8String);
        }
    }
    const auto *raw = static_cast<const uint8_t *>(bc.bytes);
    const size_t len = static_cast<size_t>(bc.length);
    const bool isMtlb = (len >= 4u && std::memcmp(raw, "MTLB", 4u) == 0);
    gm::native::dynlib::DynlibModule mod;
    mod.kind = isMtlb ? gm::native::dynlib::kPayloadMetallib
                      : gm::native::dynlib::kPayloadAirBitcode;
    mod.data.assign(raw, raw + len);
    _container.modules.push_back(std::move(mod));

    std::vector<uint8_t> sanity;
    const auto st = gm::native::dynlib::serialize_dynlib_grdl(_container, sanity, err);
    if (st != gm::native::dynlib::DynlibStatus::Ok) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary gmDynlibError:dynlib_error_code(st)
                                                        detail:@(err.c_str())];
        }
        return nil;
    }
    for (const auto &module : _container.modules)
        gm_register_log_strings(module.data.data(), module.data.size());
    _core = std::move(core);
    _device = device;
    return self;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                  url:(NSURL *)url
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    self = [super init];
    if (!self) return nil;
    if (!gm::native::dynlib::native_dynlib_ready(
            gm::native::mtl::is_current_process_window_server(),
            std::getenv("GARNET_NATIVE_DYNLIB"))) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorUnsupported)
                       detail:@"MTLDynamicLibrary unavailable here (GARNET_NATIVE_DYNLIB=0 disables it)"];
        }
        return nil;
    }
    if (!core || !device || !url || !url.isFileURL || !url.path) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                       detail:@"expected a valid file URL for dynamic library"];
        }
        return nil;
    }
    std::vector<uint8_t> raw;
    std::string err;
    auto st = gm::native::dynlib::read_dynlib_file_secure(url.path.fileSystemRepresentation, raw, err);
    if (st != gm::native::dynlib::DynlibStatus::Ok) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary gmDynlibError:dynlib_error_code(st)
                                                        detail:@(err.c_str())];
        }
        return nil;
    }
    st = gm::native::dynlib::deserialize_dynlib_grdl(raw.data(), raw.size(), _container, err);
    if (st != gm::native::dynlib::DynlibStatus::Ok) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary gmDynlibError:dynlib_error_code(st)
                                                        detail:@(err.c_str())];
        }
        return nil;
    }
    for (const auto &module : _container.modules)
        gm_register_log_strings(module.data.data(), module.data.size());
    _core = std::move(core);
    _device = device;
    return self;
}

- (NSString *)installName {
    return [NSString stringWithUTF8String:_container.install_name.c_str()] ?: @"";
}

- (BOOL)serializeToURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!url || !url.isFileURL || !url.path) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                       detail:@"serializeToURL requires a valid file URL"];
        }
        return NO;
    }
    std::vector<uint8_t> encoded;
    std::string err;
    auto st = gm::native::dynlib::serialize_dynlib_grdl(_container, encoded, err);
    if (st != gm::native::dynlib::DynlibStatus::Ok) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary gmDynlibError:dynlib_error_code(st)
                                                        detail:@(err.c_str())];
        }
        return NO;
    }
    st = gm::native::dynlib::write_dynlib_file_secure(url.path.fileSystemRepresentation, encoded, err);
    if (st != gm::native::dynlib::DynlibStatus::Ok) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary gmDynlibError:dynlib_error_code(st)
                                                        detail:@(err.c_str())];
        }
        return NO;
    }
    return YES;
}

- (const gm::native::dynlib::DynlibContainer &)gmContainer { return _container; }

- (BOOL)gmExportsSymbol:(NSString *)symbol {
    if (!symbol || symbol.length == 0 || !symbol.UTF8String) return NO;
    const std::string want(symbol.UTF8String);
    const std::string wantBase = gm::air::extract_itanium_base_name(want);
    for (const auto &sym : _container.symbols) {
        if (sym == want ||
            (!wantBase.empty() && gm::air::extract_itanium_base_name(sym) == wantBase)) {
            return YES;
        }
    }
    return NO;
}

- (BOOL)gmResolveSymbol:(NSString *)symbol
             outBitcode:(std::vector<uint8_t> &)outBitcode
           outEntryName:(std::string &)outEntryName {
    outBitcode.clear();
    outEntryName.clear();
    if (!symbol || symbol.length == 0 || !symbol.UTF8String || _container.modules.empty()) {
        return NO;
    }
    const std::string want(symbol.UTF8String);
    const std::string wantBase = gm::air::extract_itanium_base_name(want);
    std::string matched;
    for (const auto &sym : _container.symbols) {
        if (sym == want ||
            (!wantBase.empty() && gm::air::extract_itanium_base_name(sym) == wantBase)) {
            matched = sym;
            break;
        }
    }
    if (matched.empty()) return NO;
    const auto &mod = _container.modules[0];
    if (mod.kind == gm::native::dynlib::kPayloadAirBitcode) {
        outBitcode = mod.data;
        outEntryName = std::move(matched);
        return YES;
    }
    if (mod.kind == gm::native::dynlib::kPayloadMetallib) {
        gm::air::MtlbArchive archive;
        std::string err;
        if (!gm::air::parse_mtlb(mod.data.data(), mod.data.size(), true, archive, err)) {
            return NO;
        }
        const gm::air::MtlbFunctionEntry *fn = archive.find_function(matched);
        if (!fn || !fn->has_bitcode || !fn->bitcode_ptr || fn->bitcode_size == 0u) {
            return NO;
        }
        if (fn->wrapper_ptr && fn->wrapper_size > 0u) {
            outBitcode.assign(fn->wrapper_ptr, fn->wrapper_ptr + fn->wrapper_size);
        } else {
            outBitcode.assign(fn->bitcode_ptr, fn->bitcode_ptr + fn->bitcode_size);
        }
        outEntryName = fn->name;
        return YES;
    }
    return NO;
}

@end
