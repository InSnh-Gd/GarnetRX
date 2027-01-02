/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_shell.mm - Pure-native Objective-C++ GarnetMetal.bundle shell.
 *
 * Wires the exported GarnetDevice ObjC principal class directly onto
 * src/garnet-metal/native/ and NativeMetal-AMD (AIR -> NIR -> ACO -> GFX12 UMQ /
 * SDMA 7.0). Zero external Vulkan ICD, zero translation layer, zero runtime
 * bytecode converter, and zero fake-success stubs: unimplemented Metal
 * selectors fail closed with UNSUPPORTED telemetry.
 */
#import "gm_native_mtl4_ml.h"
#import "gm_native_objc_gl.h"
#import "gm_native_system.h"
#import "gm_native_objc_reflection.h"
#import "gm_native_objc_shell.h"
#include "../../garnet-fx/garnet_fx_config_pure.h"
#import "gm_native_objc_fx.h"
#import <objc/message.h>
#import <IOKit/IOKitLib.h>
#import "gm_native_objc_binary_archive.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_counters.h"
#import "gm_native_objc_drawable.h"
#import "gm_native_objc_dynlib.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_io_queue.h"
#import "gm_native_objc_mesh.h"
#import "gm_native_objc_tile.h"
#import "gm_native_objc_tess.h"
#import "gm_native_objc_objects.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_render_pipeline_spi.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_texture.h"
#import "gm_native_objc_vft.h"
#import "gm_native_objc_mtl4_internal.h"

#include "gm_native_compute_runner.h"
#include "gm_native_ai_wmma.h"
#include "gm_native_gfx_runner.h"
#include "gm_native_icb.h"
#import "gm_native_objc_icb.h"
#include "gm_native_mem.h"
#include "gm_native_mesh_tess.h"
#include "gm_native_mtl_state.h"
#include "gm_native_nir_bundle.h"
#include "gm_native_rt_bvh8.h"
#include "gm_native_rt_ift.h"
#include "gm_native_sparse_prt.h"
#include "gm_native_surface.h"
#include "gm_native_sync.h"
#include "gm_native_tile.h"

#include "nm_air_metadata.h"
#include "nm_air_to_nir.h"
#include "../core/gm_gate_policy.h"
#include "nm_bitcode_reader.h"
#include "gm_mesa_aco_bridge.h"
#include "gm_mesa_gfx_bridge.h"
#include "nm_mtlb_parser.h"

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

namespace {

static NSError *make_native_error(GMNativeMetalErrorCode code, NSString *detail) {
    return gm::native::mtl::make_native_objc_error(static_cast<NSInteger>(code), detail);
}

static bool is_file_not_found_error(NSError *err) {
    for (NSError *cur = err; cur != nil; cur = cur.userInfo[NSUnderlyingErrorKey]) {
        if ([cur.domain isEqualToString:NSCocoaErrorDomain] &&
            (cur.code == NSFileReadNoSuchFileError || cur.code == NSFileNoSuchFileError)) {
            return true;
        }
        if ([cur.domain isEqualToString:NSPOSIXErrorDomain] && cur.code == ENOENT) {
            return true;
        }
    }
    return false;
}

static NSString *bar_class_name(gm::native::BarClass bc) {
    switch (bc) {
    case gm::native::BarClass::FullBar:
        return @"FullBar";
    case gm::native::BarClass::SmallBar:
        return @"SmallBar";
    default:
        return @"Unknown";
    }
}

static bool linked_functions_non_empty(MTLLinkedFunctions *linked) {
    if (!linked) {
        return false;
    }
    return linked.functions.count > 0 ||
           linked.privateFunctions.count > 0 ||
           linked.binaryFunctions.count > 0 ||
           linked.groups.count > 0;
}

static bool render_desc_has_linked_functions(MTLRenderPipelineDescriptor *rpd) {
    if (!rpd) {
        return false;
    }
    if ([rpd respondsToSelector:@selector(vertexLinkedFunctions)] &&
        linked_functions_non_empty(rpd.vertexLinkedFunctions)) {
        return true;
    }
    if ([rpd respondsToSelector:@selector(fragmentLinkedFunctions)] &&
        linked_functions_non_empty(rpd.fragmentLinkedFunctions)) {
        return true;
    }
    if ([rpd respondsToSelector:@selector(vertexPreloadedLibraries)] &&
        rpd.vertexPreloadedLibraries.count > 0) {
        return true;
    }
    if ([rpd respondsToSelector:@selector(fragmentPreloadedLibraries)] &&
        rpd.fragmentPreloadedLibraries.count > 0) {
        return true;
    }
    return false;
}

static NSDictionary<NSString *, id> *build_subsystem_snapshot(
    const gm::native::NativeComputeRunner &runner,
    const gm::native::BarClassification &bar) {
    const gm::native::NativeGfxRunner gfx_probe;
    const gm::native::Gmnirb1Bundle bundle_probe;

    /* Real read-only capability facts pulled from each pure-native subsystem. */
    const uint32_t bgra8_col_fmt =
        gm_gfx12_spi_col_format_for(GM_COLOR_FMT_BGRA8_UNORM, false);
    const gm_native_gfx12_wa_config_t wa = gm_native_gfx12_default_wa_config(2680u);
    const uint8_t probe_magic[4] = {0x42u, 0x43u, 0xC0u, 0xDEu};
    const uint8_t *unwrapped_ptr = nullptr;
    size_t unwrapped_size = 0;
    std::string unwrap_err;
    const bool bc_unwrap_ok =
        nm::air::unwrap_bitcode(probe_magic, sizeof(probe_magic), unwrapped_ptr, unwrapped_size, unwrap_err);
    const bool gmnirb_probe_zero_spv =
        !gm::native::gmnirb1_contains_spirv_magic(probe_magic, sizeof(probe_magic));

    return @{
        @"compute_runner" : @{
            @"initialized" : @(runner.is_initialized()),
            @"zero_page_va" : @(runner.zero_page_va()),
        },
        @"gfx_runner" : @{
            @"initialized" : @(gfx_probe.is_initialized()),
            @"spi_col_fmt_bgra8" : @(bgra8_col_fmt),
            @"hiz_wa_mode" : @(static_cast<uint32_t>(wa.hiz_wa)),
            @"has_vrs_export_bug" : @(wa.has_vrs_export_bug),
        },
        @"memory" : @{
            @"bar_class" : bar_class_name(bar.bar_class),
            @"vram_size_kb" : @(bar.vram_size_kb),
            @"vram_vis_size_kb" : @(bar.vram_vis_size_kb),
            @"visible_pct" : @(bar.visible_pct),
        },
        @"sync" : @{
            @"timeline_max_deps" : @(gm::native::kTimelineMaxDeps),
            @"shared_flag" : @(gm::native::kTimelineCreateSharedFlag),
        },
        @"surface" : @{
            @"addr3_sw_64kb_2d" : @(gm::native::kAddr3_64KB_2D),
        },
        @"nir_bundle" : @{
            @"format_version" : @(gm::native::kGmnirb1FormatVersion),
            @"header_bytes" : @(gm::native::kGmnirb1HeaderBytes),
            @"empty_entry_count" : @(bundle_probe.entries().size()),
            @"magic_probe_clean" : @(gmnirb_probe_zero_spv),
        },
        @"icb" : @{
            @"magic" : @(gm::native::kNativeIcbMagic),
            @"max_commands" : @(gm::native::kNativeIcbMaxCommands),
        },
        @"mesh_tess" : @{
            @"ngg_max_verts" : @(gm::native::kMeshGfx12NggMaxOutputVertices),
            @"ngg_max_prims" : @(gm::native::kMeshGfx12NggMaxOutputPrimitives),
            @"max_payload_bytes" : @(gm::native::kMeshMaxPayloadBytes),
        },
        @"tile" : @{
            @"max_lds_bytes" : @(gm::native::kTileMaxLdsBytes),
            @"max_color_attachments" : @(gm::native::kTileMaxColorAttachments),
        },
        @"sparse_prt" : @{
            @"page_size_64k" : @(gm::native::kSparsePageSize64KiB),
            @"max_mip_levels" : @(gm::native::kSparseMaxMipLevels),
        },
        @"rt_bvh8" : @{
            @"node_bytes" : @(gm::native::kNativeRtBvh8NodeBytes),
            @"header_bytes" : @(gm::native::kNativeRtBvh8HeaderBytes),
        },
        @"rt_ift" : @{
            @"table_entry_bytes" : @(gm::native::kNativeRtFnTableEntryBytes),
            @"inline_threshold" : @(gm::native::kNativeRtIftDefaultInlineThreshold),
        },
        @"compiler" : @{
            @"frontend" : @"NativeMetal-AMD (MTLB/Bitcode/AIR->NIR)",
            @"backend" : @"Mesa 27 NIR/ACO GFX12 (static, hidden)",
            @"bitcode_unwrap_probe" : @(bc_unwrap_ok),
        },
        @"objc_compute_shell" : @{
            @"compute_queue" : @YES,
            @"buffers" : @YES,
            @"library_mtlb_and_bitcode" : @YES,
            @"compute_pipelines" : @YES,
            @"blit_copy_and_fill" : @YES,
            @"textures_and_iosurface" : @YES,
            @"samplers_and_depth_stencil" : @YES,
            @"render_pipelines_and_encoder" : @YES,
            @"drawable_present" : @YES,
            @"heaps" : @YES,
            @"events_shared_events_fences" : @YES,
        },
    };
}

static NSData * _Nullable nsdata_from_library_data(dispatch_data_t data) {
    if (!data) {
        return nil;
    }
    id obj = static_cast<id>(data);
    if ([obj isKindOfClass:[NSData class]]) {
        return [static_cast<NSData *>(obj) copy];
    }
    const void *mapped = nullptr;
    size_t size = 0u;
    dispatch_data_t contig = dispatch_data_create_map(data, &mapped, &size);
    if (!contig || !mapped || size == 0u) {
        return nil;
    }
    return [[NSData alloc] initWithBytesNoCopy:const_cast<void *>(mapped)
                                        length:size
                                   deallocator:^(void *, NSUInteger) {
                                       (void)contig;
                                   }];
}

#ifdef __APPLE__
extern "C" int sandbox_check(pid_t pid, const char *operation, int type, ...);
#ifndef SANDBOX_FILTER_NONE
#define SANDBOX_FILTER_NONE     0
#endif
#ifndef SANDBOX_FILTER_PATH
#define SANDBOX_FILTER_PATH     1
#endif
#ifndef SANDBOX_CHECK_NO_REPORT
#define SANDBOX_CHECK_NO_REPORT 0x40000000
#endif
static int gm_native_darwin_sandbox_check(void *ctx, const char *op, const char *path) {
    (void)ctx;
    if (!op) return sandbox_check(getpid(), nullptr, SANDBOX_FILTER_NONE);
    if (path && path[0]) {
        return sandbox_check(getpid(), op, SANDBOX_FILTER_PATH | SANDBOX_CHECK_NO_REPORT, path);
    }
    return sandbox_check(getpid(), op, SANDBOX_FILTER_NONE | SANDBOX_CHECK_NO_REPORT);
}

static std::once_flag g_native_bootargs_once;

static void gm_native_apply_process_triage_bootargs() {
    std::call_once(g_native_bootargs_once, [] {
        /* Skip kern.bootargs in sandboxed processes to avoid sysctl-read Seatbelt violations. */
        if (!gm::native::native_process_is_window_server() &&
            sandbox_check(getpid(), nullptr, SANDBOX_FILTER_NONE) != 0) {
            return;
        }
        char buf[2048] = {};
        size_t len = sizeof(buf) - 1u;
        if (sysctlbyname("kern.bootargs", buf, &len, nullptr, 0) != 0) {
            return;
        }
        buf[len < sizeof(buf) ? len : (sizeof(buf) - 1u)] = '\0';
        gm::native::apply_native_triage_bootargs(
            buf,
            [](void *, const char *key, const char *value) {
                (void)setenv(key, value, 0);
            },
            nullptr);
    });
}
#endif

static gm_seatbelt_latch_t g_native_seatbelt_latch = {};
static gm_admission_t g_native_admission = {};
static std::once_flag g_native_admission_once;

static bool gm_native_admission_allowed() {
    std::call_once(g_native_admission_once, [] {
        gm_platform_ops_t platform = gm_platform_posix_default();
#ifdef __APPLE__
        platform.sandbox_check_fn = gm_native_darwin_sandbox_check;
#endif
        NSString *bundle = NSBundle.mainBundle.bundleIdentifier;
        const char *bundle_id = bundle ? bundle.UTF8String : "";
        const char *process = getprogname() ?: "";
        gm_gate_evaluate_admission(&platform, &g_native_seatbelt_latch,
                                   process, bundle_id, (uint32_t)geteuid(),
                                   GM_PATH_KILL_PRIMARY,
                                   GM_PATH_DENY_DIR_PRIMARY "/" GM_PATH_DENY_FILENAME,
                                   GM_PATH_DENY_DIR_LEGACY "/" GM_PATH_DENY_FILENAME,
                                   &g_native_admission);
    });
    return g_native_admission.admitted;
}

static int gm_native_registry_bool(io_registry_entry_t entry, CFStringRef key) {
    if (!entry) return -1;
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!value) return -1;
    int result = -1;
    if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
        result = CFBooleanGetValue((CFBooleanRef)value) ? 1 : 0;
    } else if (CFGetTypeID(value) == CFNumberGetTypeID()) {
        int64_t number = 0;
        if (CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, &number))
            result = number != 0 ? 1 : 0;
    }
    CFRelease(value);
    return result;
}

static BOOL gm_native_headless_for_port(uint32_t port) {
    const int display_active = gm_native_registry_bool((io_registry_entry_t)port,
                                                       CFSTR("Garnet,DisplayActive"));
    if (display_active >= 0) return display_active == 0 ? YES : NO;

    io_service_t service = (io_service_t)port;
    bool owns_service = false;
    if (!service) {
        service = IOServiceGetMatchingService(kIOMainPortDefault,
                                              IOServiceMatching("GarnetAccelerator"));
        owns_service = service != IO_OBJECT_NULL;
    }
    io_connect_t connection = IO_OBJECT_NULL;
    if (service && IOServiceOpen(service, mach_task_self(), GM_GRNT_MAGIC, &connection) == KERN_SUCCESS) {
        uint64_t hello_in[2] = { GM_GRNT_ABI_VERSION, GM_GRNT_HELLO_MINOR_CAP };
        uint64_t hello_out[4] = {};
        uint32_t hello_count = 4u;
        const kern_return_t hello_result = IOConnectCallMethod(
            connection, GM_GRNT_SEL_HELLO, hello_in, 2u, nullptr, 0u,
            hello_out, &hello_count, nullptr, nullptr);
        uint8_t info[GM_GRNT_QUERYINFO_BYTES] = {};
        size_t info_size = sizeof(info);
        const kern_return_t result = IOConnectCallMethod(
            connection, GM_GRNT_SEL_QUERYINFO, nullptr, 0u, nullptr, 0u,
            nullptr, nullptr, info, &info_size);
        IOServiceClose(connection);
        if (hello_result == KERN_SUCCESS && hello_count >= 4u &&
            result == KERN_SUCCESS && info_size == sizeof(info)) {
            uint32_t flags = 0u;
            std::memcpy(&flags, info + sizeof(uint32_t) * 2u, sizeof(flags));
            if (owns_service) IOObjectRelease(service);
            return (flags & GM_GRNT_INFO_FLAG_DISPLAY_ACTIVE) == 0u ? YES : NO;
        }
    }
    if (owns_service) IOObjectRelease(service);
    return YES;
}

} // namespace

/* Same values as MTLPipelineOptionBindingInfo / BufferTypeInfo. */
static constexpr MTLPipelineOption kReflectionOptions = MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo;

/* CoreAnimation asks for the GPU family with every surface it creates, so the environment is read once. */
struct CapabilityEnv {
    const char *mesh = std::getenv("GARNET_NATIVE_MESH");
    const char *rt = std::getenv("GARNET_NATIVE_RT");
    const char *metal4 = std::getenv("GARNET_METAL4");
    const char *wmma = std::getenv("GARNET_MLX_WMMA");
    const char *vft = std::getenv("GARNET_NATIVE_VFT");
    const char *dynlib = std::getenv("GARNET_NATIVE_DYNLIB");
    const char *cap_override = std::getenv("GARNET_NATIVE_CAP_OVERRIDE");
};
static const CapabilityEnv &capability_env() {
    static const CapabilityEnv env;
    return env;
}

@implementation GarnetDevice {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    NSString *_deviceName;
    uint64_t _registryID;
    BOOL _ready;
    BOOL _headless;
}

- (nullable instancetype)initLiveWithError:(NSError * _Nullable * _Nullable)error {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetAccelerator"));
    self = [self initWithAcceleratorPort:service error:error];
    if (service) IOObjectRelease(service);
    return self;
}

- (nullable instancetype)initWithAcceleratorPort:(uint32_t)port error:(NSError * _Nullable * _Nullable)error {
    self = port ? [super initWithAcceleratorPort:port] : nil;
    if (!self) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed,
                                       @"failed to allocate GarnetDevice");
        }
        return nil;
    }

    if (!gm_native_kernel_compatible(port)) {
        if (error) *error = make_native_error(GMNativeMetalErrorInitFailed, @"the kernel driver is too old");
        return nil;
    }
#ifdef __APPLE__
    gm_native_apply_process_triage_bootargs();
#endif
    if (!gm_native_admission_allowed()) {
        if (error) *error = make_native_error(GMNativeMetalErrorInitFailed,
                                               @"device admission denied");
        return nil;
    }

    _headless = gm_native_headless_for_port(port);

    auto core = std::make_shared<gm::native::mtl::GarnetDeviceCore>();
    core->unsupportedCalls.store(0ull, std::memory_order_relaxed);
    core->runner = std::make_unique<gm::native::NativeComputeRunner>();

    std::string err;
    if (!core->runner->init(err)) {
        NSString *msg = [NSString stringWithFormat:@"NativeComputeRunner::init failed: %s",
                                                   err.c_str()];
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed, msg);
        }
        core->runner.reset();
        return nil;
    }

    core->barInfo = gm::native::classify_bar_from_radeon_info(core->runner->radeon_info());
    core->memoryLimits = gm::native::mtl::device_memory_limits(core->barInfo.vram_size_kb * 1024ull);

    std::string surfErr;
    core->surfaceCtxReady =
        core->surfaceCtx.init_from_radeon_info(core->runner->radeon_info(), surfErr);
    if (!core->surfaceCtxReady && gm::native::mtl::is_current_process_window_server()) {
        /* Fail closed in WindowServer so macOS falls back to visible software compositing
         * instead of a black screen with hardware cursor when surface layout init fails. */
        if (error) {
            NSString *msg = [NSString stringWithFormat:@"surface context init failed in WindowServer: %s",
                                                       surfErr.c_str()];
            *error = make_native_error(GMNativeMetalErrorInitFailed, msg);
        }
        core->runner.reset();
        return nil;
    }

    const std::string &mkt = core->runner->marketing_name();
    _deviceName = mkt.empty()
                      ? @"Garnet Native GFX12"
                      : [NSString stringWithUTF8String:mkt.c_str()];
    if (!_deviceName) {
        _deviceName = @"Garnet Native GFX12";
    }
    /* Display, video and shared texture code finds the GPU through this registry entry. */
    (void)IORegistryEntryGetRegistryEntryID(port, &_registryID);
    _core = std::move(core);
    _ready = YES;
    /* The inherited limit and feature tables are filled from the queries this class answers. */
    for (const char *name : {"initGPUFamilySupport", "initLimits", "initFeatureQueries"}) {
        SEL sel = sel_registerName(name);
        if ([self respondsToSelector:sel]) reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(self, sel);
    }
    gm_native_fx_install_hooks();
    gm_native_system_attach(port);
    return self;
}

- (instancetype)init {
    return [self initLiveWithError:nil];
}

- (void)dealloc {
    /* _core is released via shared_ptr so in-flight buffers/queues stay safe. */
    _core.reset();
}

+ (nullable GarnetDevice *)createDefaultDeviceWithError:(NSError * _Nullable * _Nullable)error {
    return [[GarnetDevice alloc] initLiveWithError:error];
}

+ (NSArray<GarnetDevice *> *)copyAllDevices {
    NSError *err = nil;
    GarnetDevice *dev = [GarnetDevice createDefaultDeviceWithError:&err];
    if (!dev) {
        return @[];
    }
    return @[ dev ];
}

+ (NSDictionary<NSString *, id> *)probeInfoWithError:(NSError * _Nullable * _Nullable)error {
    GarnetDevice *dev = [GarnetDevice createDefaultDeviceWithError:error];
    if (!dev) {
        return @{
            @"ok" : @NO,
            @"error" : (*error).localizedDescription ?: @"probe initialization failed",
        };
    }
    NSMutableDictionary<NSString *, id> *info = [[dev deviceInfoDictionary] mutableCopy];
    info[@"ok"] = @YES;
    return info;
}

- (BOOL)isReady {
    return _ready;
}

- (NSString *)name {
    return _deviceName;
}

- (uint64_t)registryID {
    return _registryID;
}

- (BOOL)isLowPower {
    return NO;
}

- (BOOL)isHeadless {
    return _headless;
}

- (BOOL)isRemovable {
    return NO;
}

- (BOOL)hasUnifiedMemory {
    return NO;
}

/* Compute kernels compile in the calling process, one per thread. Apps size their compile
 * threads with this value. */
- (NSUInteger)maximumConcurrentCompilationTaskCount {
    int32_t cores = 0;
    size_t size = sizeof(cores);
    if (sysctlbyname("hw.physicalcpu", &cores, &size, nullptr, 0) != 0) return 2;
    return static_cast<NSUInteger>(std::max(cores, 2));
}

- (uint64_t)recommendedMaxWorkingSetSize {
    return _core ? _core->memoryLimits.working_set : 0ull;
}

- (MTLSize)maxThreadsPerThreadgroup {
    return MTLSizeMake(gm::native::mtl::kMaxThreadgroupAxis,
                       gm::native::mtl::kMaxThreadgroupAxis,
                       gm::native::mtl::kMaxThreadgroupAxis);
}

- (gm::native::mtl::NativeCapabilityMatrix)gmCapabilityMatrix {
    gm::native::mtl::NativeCapabilityMatrix caps;
    caps.is_window_server = gm::native::mtl::is_current_process_window_server();
    if (_core && _ready) {
        caps.compute_ready = (_core->runner && _core->runner->is_initialized());
        caps.render_ready = _core->surfaceCtxReady;
    }
    /* Each flag follows what this process can actually run, so supportsFamily: hides nothing that
     * works and claims nothing whose bundle or kernel support is missing. */
    const bool isWs = caps.is_window_server;
    caps.tiled_blit_ready = caps.compute_ready && caps.render_ready;
    caps.sparse_heap_ready = caps.compute_ready;
    caps.mesh_tess_ready = gm::native::mesh::native_mesh_ready(
        isWs, capability_env().mesh, caps.render_ready);
    const bool hasRtBundle =
        !isWs && _core && _ready && [GarnetNativeRtBundleRuntime hasValidBundleForCore:_core];
    caps.rt_ready = gm::native::rt::native_rt_ready(
        isWs, capability_env().rt, hasRtBundle);
    caps.fx_ready = caps.compute_ready && [self gmFXAvailable];
    caps.metal4_disabled = garnet_fx_cfg_is_false(capability_env().metal4);
    caps.wmma_ready = caps.compute_ready &&
                      gm::native::native_ai_wmma_enabled(isWs, capability_env().wmma);
    return caps;
}

- (BOOL)supportsRaytracing {
    return [self gmCapabilityMatrix].rt_ready ? YES : NO;
}

- (BOOL)supportsRaytracingFromRender {
    return [self supportsRaytracing];
}

- (BOOL)supportsFunctionPointers {
    return gm::native::vft::native_vft_ready(
               gm::native::mtl::is_current_process_window_server(),
               capability_env().vft)
               ? YES
               : NO;
}

- (BOOL)supportsFunctionPointersFromRender {
    return gm::native::vft::native_vft_ready(
               gm::native::mtl::is_current_process_window_server(),
               capability_env().vft)
               ? YES
               : NO;
}

- (BOOL)supportsDynamicLibraries {
    return gm::native::dynlib::native_dynlib_ready(
               gm::native::mtl::is_current_process_window_server(),
               capability_env().dynlib)
               ? YES
               : NO;
}

- (BOOL)supportsRenderDynamicLibraries {
    return [self supportsDynamicLibraries];
}

- (nullable id)newDynamicLibrary:(id)library error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!_core || !_ready) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                       detail:@"GarnetDevice is not initialized"];
        }
        return nil;
    }
    return [[GarnetNativeDynamicLibrary alloc] initWithCore:_core
                                                    device:self
                                                   library:library
                                                     error:error];
}

- (nullable id)newDynamicLibraryWithURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!_core || !_ready) {
        if (error) {
            *error = [GarnetNativeDynamicLibrary
                gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                       detail:@"GarnetDevice is not initialized"];
        }
        return nil;
    }
    return [[GarnetNativeDynamicLibrary alloc] initWithCore:_core
                                                    device:self
                                                       url:url
                                                     error:error];
}

- (BOOL)supportsPrimitiveMotionBlur {
    return gm::native::rt::native_rt_motion_ready(
               gm::native::mtl::is_current_process_window_server(),
               std::getenv("GARNET_RT_MOTION"),
               [self gmCapabilityMatrix].rt_ready)
               ? YES
               : NO;
}

- (NSUInteger)currentAllocatedSize {
    if (!_core || !_ready) return 0u;
    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
    return _core->runner ? static_cast<NSUInteger>(_core->runner->client_resource_bytes()) : 0u;
}

- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    MTLAccelerationStructureSizes zero = {0, 0, 0};
    if (@available(macOS 26.0, *)) {
        if ([descriptor isKindOfClass:MTL4AccelerationStructureDescriptor.class])
            descriptor = gm_mtl4_as_descriptor(self, (MTL4AccelerationStructureDescriptor *)descriptor,
                                               NO, nil);
    }
    if (!descriptor) {
        return zero;
    }

    gm::native::NativeRtBvh8BuildRequest req;
    req.mode = gm::native::NativeRtBuildMode::Build;
    req.require_va_validation = false;

    const NSUInteger usage = (NSUInteger)descriptor.usage;
    if (usage & MTLAccelerationStructureUsageRefit) {
        req.usage_flags |= gm::native::NATIVE_RT_USAGE_ALLOW_REFIT;
    }
    if (usage & MTLAccelerationStructureUsagePreferFastBuild) {
        req.usage_flags |= gm::native::NATIVE_RT_USAGE_PREFER_FAST_BUILD;
    }
    /* ExtendedLimits / PreferFastTrace (PreferFastIntersection on newer SDKs) /
     * MinimizeMemory use stable Metal ABI bit positions; match them numerically
     * so this file builds against SDKs that predate the named constants. */
    if (usage & (1u << 2)) {
        req.usage_flags |= gm::native::NATIVE_RT_USAGE_EXTENDED_LIMITS;
    }
    if (usage & (1u << 4)) {
        req.usage_flags |= gm::native::NATIVE_RT_USAGE_PREFER_FAST_TRACE;
    }
    if (usage & (1u << 5)) {
        req.usage_flags |= gm::native::NATIVE_RT_USAGE_MINIMIZE_MEMORY;
    }

    if ([descriptor isKindOfClass:MTLPrimitiveAccelerationStructureDescriptor.class]) {
        MTLPrimitiveAccelerationStructureDescriptor *primitive =
            (MTLPrimitiveAccelerationStructureDescriptor *)descriptor;
        const bool isWs = gm::native::mtl::is_current_process_window_server();
        const bool rtReady = [self gmCapabilityMatrix].rt_ready;
        const bool curvesReady =
            gm::native::rt::native_rt_curves_ready(isWs, std::getenv("GARNET_RT_CURVES"), rtReady);
        const bool motionReady =
            gm::native::rt::native_rt_motion_ready(isWs, std::getenv("GARNET_RT_MOTION"), rtReady);
        const uint64_t kfCount = static_cast<uint64_t>(primitive.motionKeyframeCount);
        const bool hasMotion = (kfCount > 1ull);
        if (hasMotion && !motionReady) {
            return zero;
        }
        if (!hasMotion && !gm::native::rt::validate_motion_keyframes(kfCount)) {
            return zero;
        }
        NSArray<MTLAccelerationStructureGeometryDescriptor *> *geometries =
            primitive.geometryDescriptors;
        if (geometries.count == 0) {
            return zero;
        }

        Class curveCls = NSClassFromString(@"MTLAccelerationStructureCurveGeometryDescriptor");
        Class motTriCls = NSClassFromString(@"MTLAccelerationStructureMotionTriangleGeometryDescriptor");
        Class motBoxCls = NSClassFromString(@"MTLAccelerationStructureMotionBoundingBoxGeometryDescriptor");

        req.level = gm::native::NativeRtAsLevel::Blas;
        req.geometries.reserve(geometries.count);
        for (MTLAccelerationStructureGeometryDescriptor *geometry in geometries) {
            if (!geometry) {
                return zero;
            }

            gm::native::NativeRtGeometryDesc geom;
            geom.opaque = geometry.opaque ? true : false;

            if (curveCls && [geometry isKindOfClass:curveCls]) {
                if (!curvesReady || hasMotion) {
                    /* Combined motion-curve geometry is honestly rejected. */
                    return zero;
                }
                const NSUInteger segCount = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                    geometry, @selector(segmentCount));
                const NSUInteger basis = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                    geometry, @selector(curveBasis));
                if (segCount == 0 || segCount > UINT32_MAX ||
                    basis > gm::native::rt::kRtCurveBasisBezier) {
                    return zero;
                }
                const uint32_t splits =
                    gm::native::rt::curve_sub_splits(static_cast<uint32_t>(basis));
                if (segCount > UINT32_MAX / splits) {
                    return zero;
                }
                geom.kind = gm::native::NativeRtGeometryKind::Aabbs;
                geom.primitive_count = static_cast<uint32_t>(segCount) * splits;
                geom.vertex_stride = 24u;
                geom.index_bytes = 0u;
            } else if (motTriCls && [geometry isKindOfClass:motTriCls]) {
                if (!motionReady || !hasMotion) {
                    return zero;
                }
                const NSUInteger triCount = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                    geometry, @selector(triangleCount));
                if (triCount == 0 || triCount > UINT32_MAX) {
                    return zero;
                }
                geom.kind = gm::native::NativeRtGeometryKind::Aabbs;
                geom.primitive_count = static_cast<uint32_t>(triCount);
                geom.vertex_stride = 24u;
                geom.index_bytes = 0u;
            } else if (motBoxCls && [geometry isKindOfClass:motBoxCls]) {
                if (!motionReady || !hasMotion) {
                    return zero;
                }
                const NSUInteger boxCount = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                    geometry, @selector(boundingBoxCount));
                if (boxCount == 0 || boxCount > UINT32_MAX) {
                    return zero;
                }
                geom.kind = gm::native::NativeRtGeometryKind::Aabbs;
                geom.primitive_count = static_cast<uint32_t>(boxCount);
                geom.vertex_stride = 24u;
                geom.index_bytes = 0u;
            } else if ([geometry isKindOfClass:MTLAccelerationStructureTriangleGeometryDescriptor.class]) {
                MTLAccelerationStructureTriangleGeometryDescriptor *tri =
                    (MTLAccelerationStructureTriangleGeometryDescriptor *)geometry;
                if (tri.triangleCount == 0 || tri.triangleCount > UINT32_MAX) {
                    return zero;
                }
                const NSUInteger stride = tri.vertexStride ? tri.vertexStride : 12u;
                if (stride > UINT32_MAX) {
                    return zero;
                }
                geom.kind = gm::native::NativeRtGeometryKind::Triangles;
                geom.primitive_count = (uint32_t)tri.triangleCount;
                geom.vertex_stride = (uint32_t)stride;
                if (tri.indexBuffer) {
                    if (tri.indexType == MTLIndexTypeUInt16) {
                        geom.index_bytes = 2u;
                    } else if (tri.indexType == MTLIndexTypeUInt32) {
                        geom.index_bytes = 4u;
                    } else {
                        return zero;
                    }
                } else {
                    geom.index_bytes = 0u;
                }
            } else if ([geometry isKindOfClass:MTLAccelerationStructureBoundingBoxGeometryDescriptor.class]) {
                MTLAccelerationStructureBoundingBoxGeometryDescriptor *box =
                    (MTLAccelerationStructureBoundingBoxGeometryDescriptor *)geometry;
                if (box.boundingBoxCount == 0 || box.boundingBoxCount > UINT32_MAX) {
                    return zero;
                }
                const NSUInteger stride = box.boundingBoxStride ? box.boundingBoxStride : 24u;
                if (stride > UINT32_MAX) {
                    return zero;
                }
                geom.kind = gm::native::NativeRtGeometryKind::Aabbs;
                geom.primitive_count = (uint32_t)box.boundingBoxCount;
                geom.vertex_stride = (uint32_t)stride;
                geom.index_bytes = 0u;
            } else {
                return zero;
            }

            req.geometries.push_back(geom);
        }
    } else if ([descriptor isKindOfClass:MTLInstanceAccelerationStructureDescriptor.class]) {
        MTLInstanceAccelerationStructureDescriptor *instances =
            (MTLInstanceAccelerationStructureDescriptor *)descriptor;
        if (instances.instanceCount == 0 || instances.instanceCount > UINT32_MAX) {
            return zero;
        }
        const NSUInteger stride = instances.instanceDescriptorStride;
        if (stride > UINT32_MAX) {
            return zero;
        }

        req.level = gm::native::NativeRtAsLevel::Tlas;
        req.instances.instance_count = (uint32_t)instances.instanceCount;
        if (instances.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeDefault) {
            req.instances.format = gm::native::NativeRtInstanceDescFormat::Default;
            req.instances.stride_bytes = stride ? (uint32_t)stride : 64u;
        } else if (instances.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeUserID) {
            req.instances.format = gm::native::NativeRtInstanceDescFormat::UserId;
            req.instances.stride_bytes = stride ? (uint32_t)stride : 68u;
        } else if (instances.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeMotion) {
            const bool isWs = gm::native::mtl::is_current_process_window_server();
            const bool rtReady = [self gmCapabilityMatrix].rt_ready;
            if (!gm::native::rt::native_rt_motion_ready(isWs, std::getenv("GARNET_RT_MOTION"), rtReady) ||
                (stride != 0 && stride < 44u)) {
                return zero;
            }
            req.instances.format = gm::native::NativeRtInstanceDescFormat::Motion;
            req.instances.stride_bytes = stride ? (uint32_t)stride : 44u;
            req.instances.has_motion_transforms = true;
            req.instances.motion_transform_count =
                instances.motionTransformCount > UINT32_MAX ? 0u : (uint32_t)instances.motionTransformCount;
        } else {
            return zero;
        }
        req.instances.matrix_layout = gm::native::NativeRtMatrixLayout::ColumnMajor;
    } else if (NSClassFromString(@"MTLIndirectInstanceAccelerationStructureDescriptor") &&
               [descriptor isKindOfClass:NSClassFromString(@"MTLIndirectInstanceAccelerationStructureDescriptor")]) {
        const NSUInteger maxCount = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(maxInstanceCount));
        const NSUInteger descType = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(instanceDescriptorType));
        const NSUInteger stride = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(instanceDescriptorStride));
        if (maxCount == 0 || maxCount > UINT32_MAX ||
            descType != 3u /* MTLAccelerationStructureInstanceDescriptorTypeIndirect */ ||
            stride > UINT32_MAX || (stride != 0 && stride < 72u)) {
            return zero;
        }
        req.level = gm::native::NativeRtAsLevel::Tlas;
        req.instances.instance_count = (uint32_t)maxCount;
        req.instances.format = gm::native::NativeRtInstanceDescFormat::UserId;
        req.instances.stride_bytes = stride ? (uint32_t)stride : 72u;
        req.instances.matrix_layout = gm::native::NativeRtMatrixLayout::ColumnMajor;
    } else {
        return zero;
    }

    gm::native::NativeRtBvh8MemoryPlan plan;
    if (gm::native::native_rt_bvh8_plan_memory(req, plan) != gm::native::NativeRtBvh8Status::Ok) {
        return zero;
    }

    const bool isTlas = (req.level == gm::native::NativeRtAsLevel::Tlas);
    const uint64_t buildScratch =
        gm::native::rt::reported_scratch_size_with_align_slack(plan.build_scratch_bytes);
    if (plan.build_scratch_bytes > 0ull && buildScratch == 0ull) {
        return zero;
    }
    uint64_t refitScratch = 0ull;
    if (req.usage_flags & gm::native::NATIVE_RT_USAGE_ALLOW_REFIT) {
        const uint64_t rawRefit = gm::native::rt::effective_refit_scratch_bytes(
            isTlas, plan.update_scratch_bytes, plan.build_scratch_bytes);
        refitScratch = gm::native::rt::reported_scratch_size_with_align_slack(rawRefit);
        if (rawRefit > 0ull && refitScratch == 0ull) {
            return zero;
        }
    }
    MTLAccelerationStructureSizes sizes = {0, 0, 0};
    sizes.accelerationStructureSize = (NSUInteger)plan.result_bytes;
    sizes.buildScratchBufferSize = (NSUInteger)buildScratch;
    sizes.refitScratchBufferSize = (NSUInteger)refitScratch;
    return sizes;
}

- (NSUInteger)sparseTileSizeInBytes {
    return gm::native::kSparsePageSize64KiB;
}

- (NSUInteger)sparseTileSizeInBytesForSparsePageSize:(MTLSparsePageSize)pageSize {
    switch (pageSize) {
        case MTLSparsePageSize16: return gm::native::kSparsePageSize16KiB;
        case MTLSparsePageSize64: return gm::native::kSparsePageSize64KiB;
        default: return 0;
    }
}

- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount {
    return gm_sparse_tile_size(textureType, pixelFormat, sampleCount,
                               static_cast<NSInteger>(gm::native::SparsePageSize::Size64KiB));
}

- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
                          sparsePageSize:(MTLSparsePageSize)pageSize {
    if (![self sparseTileSizeInBytesForSparsePageSize:pageSize])
        return MTLSizeMake(0, 0, 0);
    return gm_sparse_tile_size(textureType, pixelFormat, sampleCount, pageSize);
}

- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily {
    const gm::native::mtl::NativeCapabilityMatrix caps = [self gmCapabilityMatrix];
    const char *env = capability_env().cap_override;
    if (gm::native::mtl::native_cap_override_enabled(caps.is_window_server, env)) {
        static std::once_flag sOverrideLogOnce;
        std::call_once(sOverrideLogOnce, []() {
            NSLog(@"GarnetNative: DIAGNOSTIC GARNET_NATIVE_CAP_OVERRIDE=1 active "
                  @"(gap-probe only; default remains OFF; Apple* and WindowServer stay restricted)");
        });
    }
    return gm::native::mtl::eval_supports_gpu_family(
               static_cast<int64_t>(gpuFamily), caps, env) ? YES : NO;
}

- (NSArray<id<MTLCounterSet>> *)counterSets {
    return gm::native::mtl::device_counter_sets(_core);
}

- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint {
    return gm::native::mtl::device_supports_counter_sampling(_core, samplingPoint);
}

- (nullable id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)descriptor
                                                                     error:(NSError * _Nullable * _Nullable)error {
    return gm::native::mtl::device_new_counter_sample_buffer(_core, self, descriptor, error);
}

- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp {
    gm::native::mtl::device_sample_timestamps(_core, cpuTimestamp, gpuTimestamp);
}

- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count {
    const uint32_t maxAmp = gm::native::mtl::native_vertex_amp_max_count();
    return (count >= 1u && count <= maxAmp) ? YES : NO;
}

/* Rasterization rate maps are a feature of Apple GPUs; Macs with AMD GPUs report none. */
- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)layerCount {
    (void)layerCount;
    return NO;
}

- (nullable id<MTLRasterizationRateMap>)newRasterizationRateMapWithDescriptor:(MTLRasterizationRateMapDescriptor *)descriptor {
    (void)descriptor;
    return nil;
}

- (uint64_t)unsupportedSelectorCalls {
    return _core ? _core->unsupportedCalls.load(std::memory_order_relaxed) : 0ull;
}

- (NSDictionary<NSString *, id> *)deviceInfoDictionary {
    if (!_core) {
        return @{
            @"ready" : @NO,
            @"unsupported_selector_calls" : @0,
        };
    }
    std::lock_guard<std::mutex> lock(_core->runnerMutex);
    if (!_core->runner || !_core->runner->is_initialized()) {
        return @{
            @"ready" : @NO,
            @"unsupported_selector_calls" : @(self.unsupportedSelectorCalls),
        };
    }
    const gm_native_gpu_profile_t &prof = _core->runner->gpu_profile();
    const gm::native::mtl::NativeCapabilityMatrix caps = [self gmCapabilityMatrix];
    const char *capEnv = capability_env().cap_override;
    const bool capOverrideActive =
        gm::native::mtl::native_cap_override_enabled(caps.is_window_server, capEnv);
    return @{
        @"ready" : @YES,
        @"name" : _deviceName,
        @"registry_id" : @(_registryID),
        @"is_gfx12" : @(prof.is_gfx12),
        @"gc_ver" : @(prof.gc_version),
        @"num_se" : @(prof.num_se),
        @"num_cu" : @(prof.num_cu),
        @"max_scratch_waves" : @(prof.max_scratch_waves),
        @"zero_page_va" : @(_core->runner->zero_page_va()),
        @"bar_class" : bar_class_name(_core->barInfo.bar_class),
        @"vram_size_kb" : @(_core->barInfo.vram_size_kb),
        @"vram_vis_size_kb" : @(_core->barInfo.vram_vis_size_kb),
        @"visible_pct" : @(_core->barInfo.visible_pct),
        @"unsupported_selector_calls" : @(self.unsupportedSelectorCalls),
        @"capabilities" : @{
            @"compute_ready" : @(caps.compute_ready),
            @"render_ready" : @(caps.render_ready),
            @"tiled_blit_ready" : @(caps.tiled_blit_ready),
            @"sparse_heap_ready" : @(caps.sparse_heap_ready),
            @"mesh_tess_ready" : @(caps.mesh_tess_ready),
            @"rt_ready" : @(caps.rt_ready),
            @"fx_ready" : @(caps.fx_ready),
            @"wmma_ready" : @(caps.wmma_ready),
            @"is_window_server" : @(caps.is_window_server),
            @"cap_override_active" : @(capOverrideActive),
            @"supports_mac2" : @(gm::native::mtl::eval_supports_gpu_family(2002, caps, capEnv)),
            @"supports_metal3" : @(gm::native::mtl::eval_supports_gpu_family(5001, caps, capEnv)),
            @"supports_metal4" : @(gm::native::mtl::eval_supports_gpu_family(5002, caps, capEnv)),
        },
        @"subsystems" : build_subsystem_snapshot(*_core->runner, _core->barInfo),
    };
}

- (BOOL)runAirVecAddSmokeWithBitcode:(NSData *)bitcode
                           entryName:(NSString *)entryName
                               error:(NSError * _Nullable * _Nullable)error {
    return [self runAirVecAddSmokeWithBitcode:bitcode
                                    entryName:entryName
                                   outDetails:nil
                                        error:error];
}

- (BOOL)runAirVecAddSmokeWithBitcode:(NSData *)bitcode
                           entryName:(NSString *)entryName
                          outDetails:(NSDictionary<NSString *, id> * _Nullable * _Nullable)outDetails
                               error:(NSError * _Nullable * _Nullable)error {
    if (!bitcode || bitcode.length == 0 || !entryName || entryName.length == 0) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                       @"bitcode and entryName must be non-empty");
        }
        return NO;
    }
    if (!_core) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed,
                                       @"GarnetDevice compute runner is not initialized");
        }
        return NO;
    }

    std::lock_guard<std::mutex> lock(_core->runnerMutex);
    auto *runner = _core->runner.get();
    if (!runner || !runner->is_initialized()) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed,
                                       @"GarnetDevice compute runner is not initialized");
        }
        return NO;
    }

    constexpr uint32_t kCount = 64u;
    constexpr uint64_t kBytes = static_cast<uint64_t>(kCount) * sizeof(float);
    const uint32_t local_size[3] = {kCount, 1u, 1u};

    gm::native::NativeCompiledKernel kernel;
    std::string err;
    const bool compiled = runner->compile_air_bitcode(
        static_cast<const uint8_t *>(bitcode.bytes),
        static_cast<size_t>(bitcode.length),
        std::string(entryName.UTF8String),
        local_size,
        kernel,
        err);
    if (!compiled) {
        if (error) {
            *error = make_native_error(
                GMNativeMetalErrorCompileFailed,
                [NSString stringWithFormat:@"AIR->NIR->ACO compile failed: %s", err.c_str()]);
        }
        return NO;
    }

    gm::native::NativeBuffer buf_a, buf_b, buf_dst;
    auto cleanup = [&]() {
        runner->free_buffer(buf_dst);
        runner->free_buffer(buf_b);
        runner->free_buffer(buf_a);
    };

    if (!runner->alloc_buffer(kBytes, false, buf_a, err) ||
        !runner->alloc_buffer(kBytes, false, buf_b, err) ||
        !runner->alloc_buffer(kBytes, false, buf_dst, err)) {
        cleanup();
        if (error) {
            *error = make_native_error(
                GMNativeMetalErrorDispatchFailed,
                [NSString stringWithFormat:@"buffer allocation failed: %s", err.c_str()]);
        }
        return NO;
    }

    auto *a = static_cast<float *>(buf_a.cpu);
    auto *b = static_cast<float *>(buf_b.cpu);
    auto *dst = static_cast<float *>(buf_dst.cpu);
    if (!a || !b || !dst) {
        cleanup();
        if (error) {
            *error = make_native_error(GMNativeMetalErrorDispatchFailed,
                                       @"allocated smoke buffers are not CPU-mapped");
        }
        return NO;
    }
    for (uint32_t i = 0; i < kCount; ++i) {
        a[i] = static_cast<float>(i) * 1.25f + 0.5f;
        b[i] = static_cast<float>(kCount - i) * 0.75f - 3.0f;
        dst[i] = -9999.0f;
    }

    gm::native::NativeDispatchSpec disp;
    disp.kernel = &kernel;
    disp.threads[0] = kCount;
    disp.threads[1] = 1u;
    disp.threads[2] = 1u;
    disp.groups[0] = 1u;
    disp.groups[1] = 1u;
    disp.groups[2] = 1u;
    disp.buffer_vas = {buf_a.gpu_va, buf_b.gpu_va, buf_dst.gpu_va};
    disp.buffer_access_flags = {
        GM_NATIVE_HAZARD_ACCESS_READ,
        GM_NATIVE_HAZARD_ACCESS_READ,
        GM_NATIVE_HAZARD_ACCESS_WRITE,
    };

    const gm::native::NativeSubmitResult res = runner->run_dispatches({disp});
    if (!res.ok) {
        cleanup();
        if (error) {
            *error = make_native_error(
                GMNativeMetalErrorDispatchFailed,
                [NSString stringWithFormat:@"UMQ dispatch failed: %s", res.error.c_str()]);
        }
        return NO;
    }

    uint32_t mismatches = 0u;
    double max_err = 0.0;
    for (uint32_t i = 0; i < kCount; ++i) {
        const float expected = a[i] + b[i];
        const double diff = std::fabs(static_cast<double>(dst[i]) - static_cast<double>(expected));
        if (diff > max_err) {
            max_err = diff;
        }
        if (diff != 0.0) {
            ++mismatches;
        }
    }

    if (outDetails) {
        *outDetails = @{
            @"entry_name" : entryName,
            @"elements" : @(kCount),
            @"mismatches" : @(mismatches),
            @"max_err" : @(max_err),
            @"used_umq" : @(res.used_umq),
            @"seqno" : @(res.seqno),
            @"ib_dwords" : @(res.ib_dwords),
            @"code_size_bytes" : @(kernel.code_size),
            @"wave_size" : @(kernel.wave_size),
            @"num_vgprs" : @(kernel.num_vgprs),
            @"num_sgprs" : @(kernel.num_sgprs),
            @"lds_bytes" : @(kernel.lds_bytes),
        };
    }

    cleanup();

    if (mismatches != 0u || !res.used_umq) {
        if (error) {
            *error = make_native_error(
                GMNativeMetalErrorDispatchFailed,
                [NSString stringWithFormat:@"smoke verification failed: mismatches=%u max_err=%f used_umq=%d",
                                           mismatches, max_err, res.used_umq ? 1 : 0]);
        }
        return NO;
    }
    return YES;
}

/* -------------------------------------------------------------------------
 * Implemented pure-native Metal Compute + Buffer + Library + Blit factories.
 * ------------------------------------------------------------------------- */

- (nullable id)newCommandQueue {
    return [self newCommandQueueWithMaxCommandBufferCount:64];
}

- (nullable id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCommandBufferCount {
    if (!_core || !_ready) {
        return nil;
    }
    return [[GarnetNativeCommandQueue alloc] initWithCore:_core
                                                   device:self
                                    maxCommandBufferCount:maxCommandBufferCount];
}

- (nullable id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    if (!_core || !_ready) {
        return nil;
    }
    return [[GarnetNativeBuffer alloc] initWithCore:_core
                                             device:self
                                             length:length
                                              bytes:nullptr
                                            options:options
                                              error:nil];
}

- (nullable id)newBufferWithBytes:(const void *)pointer
                           length:(NSUInteger)length
                          options:(MTLResourceOptions)options {
    if (!_core || !_ready || !pointer) {
        return nil;
    }
    return [[GarnetNativeBuffer alloc] initWithCore:_core
                                             device:self
                                             length:length
                                              bytes:pointer
                                            options:options
                                              error:nil];
}

- (nullable id)newLibraryWithData:(dispatch_data_t)data
                            error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!_core || !_ready) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed,
                                       @"GarnetDevice is not initialized");
        }
        return nil;
    }
    NSData *nsData = nsdata_from_library_data(data);
    if (!nsData || nsData.length == 0) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                       @"library data is nil or empty");
        }
        return nil;
    }
    return [[GarnetNativeLibrary alloc] initWithCore:_core
                                              device:self
                                                data:nsData
                                               error:error];
}

- (nullable id)newLibraryWithURL:(NSURL *)url
                           error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!_core || !_ready) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed,
                                       @"GarnetDevice is not initialized");
        }
        return nil;
    }
    if (!url) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                       @"library URL is nil");
        }
        return nil;
    }
    // MetalFX can supply the absolute metallib path as a scheme-less URL.
    if (!url.scheme && !url.baseURL && !url.query && !url.fragment &&
        [url.relativeString hasPrefix:@"/"] && ![url.relativeString hasPrefix:@"//"] &&
        url.path.isAbsolutePath) {
        url = [NSURL fileURLWithPath:url.path isDirectory:NO];
    }
    if (@available(macOS 26.0, *)) {
        BOOL handled = NO;
        id package = gm_native_ml_library((id<MTLDevice>)self, url, ^id(NSError **systemError) {
            return [super newLibraryWithURL:url error:systemError];
        }, &handled, error);
        if (handled) return package;
    }
    NSError *ioErr = nil;
    NSData *nsData = [NSData dataWithContentsOfURL:url options:NSDataReadingMappedIfSafe error:&ioErr];
    if (!nsData || nsData.length == 0) {
        if (error) {
            if (!nsData && is_file_not_found_error(ioErr)) {
                NSMutableDictionary *info = [NSMutableDictionary dictionary];
                info[NSLocalizedDescriptionKey] =
                    ioErr.localizedDescription ?: @"library file not found";
                if (ioErr) info[NSUnderlyingErrorKey] = ioErr;
                *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                             code:MTLLibraryErrorFileNotFound
                                         userInfo:info];
            } else {
                *error = ioErr ?: make_native_error(GMNativeMetalErrorInvalidArgument,
                                                    @"failed to read library URL");
            }
        }
        return nil;
    }
    return [[GarnetNativeLibrary alloc] initWithCore:_core
                                              device:self
                                                data:nsData
                                               error:error];
}

- (nullable id)newLibraryWithFile:(NSString *)filepath
                            error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!filepath || filepath.length == 0) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                       @"library filepath is nil or empty");
        }
        return nil;
    }
    return [self newLibraryWithURL:[NSURL fileURLWithPath:filepath] error:error];
}

- (nullable id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                               error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    id<MTLFunction> fn = descriptor.computeFunction;
    if (![fn isKindOfClass:[GarnetNativeFunction class]] ||
        (id)fn.device != self || fn.functionType != MTLFunctionTypeKernel) {
        if (error) *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                               @"expected a compute function on this device");
        return nil;
    }
    // The function-only compiler cannot honor linked or indirect pipelines.
    MTLLinkedFunctions *linked = descriptor.linkedFunctions;
    // Metal lazily creates an empty stage input descriptor even for compute-only kernels.
    fn = (id<MTLFunction>)gm::native::mtl::function_with_stage_input(
        static_cast<GarnetNativeFunction *>(fn), descriptor.stageInputDescriptor, error);
    if (!fn) return nil;
    std::vector<gm::native::NativeExternalLinkedTarget> extTargets;
    if (descriptor.preloadedLibraries.count) {
        if (!gm::native::dynlib::native_dynlib_ready(
                gm::native::mtl::is_current_process_window_server(),
                std::getenv("GARNET_NATIVE_DYNLIB"))) {
            return [self unsupportedSelector:_cmd error:error];
        }
        NSMutableArray<GarnetNativeDynamicLibrary *> *preloaded = [NSMutableArray array];
        std::vector<const gm::native::dynlib::DynlibContainer *> containers;
        std::vector<std::string> allPreloadedSyms;
        for (id libObj in descriptor.preloadedLibraries) {
            if (![libObj isKindOfClass:[GarnetNativeDynamicLibrary class]] ||
                [(GarnetNativeDynamicLibrary *)libObj device] != self) {
                if (error) {
                    *error = [GarnetNativeDynamicLibrary
                        gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                               detail:@"preloadedLibraries must contain GarnetNativeDynamicLibrary on this device"];
                }
                return nil;
            }
            auto *dl = static_cast<GarnetNativeDynamicLibrary *>(libObj);
            [preloaded addObject:dl];
            const auto &c = [dl gmContainer];
            containers.push_back(&c);
            allPreloadedSyms.insert(allPreloadedSyms.end(), c.symbols.begin(), c.symbols.end());
        }
        if (!containers.empty()) {
            std::vector<gm::native::dynlib::ResolvedDynlibSymbol> resolved;
            std::string rerr;
            if (gm::native::dynlib::resolve_dynlib_symbols(
                    allPreloadedSyms, containers, resolved, rerr) !=
                gm::native::dynlib::DynlibStatus::Ok) {
                if (error) {
                    *error = [GarnetNativeDynamicLibrary
                        gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorUnresolvedInstallName)
                               detail:@(rerr.c_str())];
                }
                return nil;
            }
        }
        std::unordered_set<std::string> addedSyms;
        for (GarnetNativeDynamicLibrary *dl in preloaded) {
            const auto &c = [dl gmContainer];
            for (const auto &sym : c.symbols) {
                if (!addedSyms.insert(sym).second) {
                    continue;
                }
                std::vector<uint8_t> bcVec;
                std::string entryStr;
                if (![dl gmResolveSymbol:[NSString stringWithUTF8String:sym.c_str()]
                              outBitcode:bcVec
                            outEntryName:entryStr]) {
                    if (error) {
                        *error = [GarnetNativeDynamicLibrary
                            gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorInvalidFile)
                                   detail:[NSString stringWithFormat:@"failed to resolve symbol %s from dynamic library", sym.c_str()]];
                    }
                    return nil;
                }
                gm::native::NativeExternalLinkedTarget et;
                et.bitcode = std::move(bcVec);
                et.entry_name = std::move(entryStr);
                extTargets.push_back(std::move(et));
            }
        }
    }
    NSMutableArray<id> *linkedFuncs = nil;
    std::unordered_map<std::string, std::vector<std::string>> linkedGroups;
    /* Binary functions are linked like any other visible function, so they get handles too. */
    if (linked.functions.count || linked.privateFunctions.count || linked.binaryFunctions.count ||
        linked.groups.count) {
        if (!gm::native::vft::native_vft_ready(
                gm::native::mtl::is_current_process_window_server(),
                std::getenv("GARNET_NATIVE_VFT")) &&
            ![self supportsRaytracing]) {
            return [self unsupportedSelector:_cmd error:error];
        }
        linkedFuncs = [NSMutableArray array];
        if (linked.functions.count) [linkedFuncs addObjectsFromArray:linked.functions];
        if (linked.privateFunctions.count) [linkedFuncs addObjectsFromArray:linked.privateFunctions];
        if (linked.binaryFunctions.count) [linkedFuncs addObjectsFromArray:linked.binaryFunctions];
        if (linked.groups.count) {
            for (id gkey in linked.groups) {
                if (![gkey isKindOfClass:[NSString class]] || [(NSString *)gkey length] == 0) {
                    if (error) {
                        *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                                   @"linkedFunctions.groups key must be a non-empty NSString");
                    }
                    return nil;
                }
                id gval = linked.groups[gkey];
                if (![gval isKindOfClass:[NSArray class]]) {
                    if (error) {
                        *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                                   @"linkedFunctions.groups value must be an NSArray");
                    }
                    return nil;
                }
                std::vector<std::string> members;
                for (id gfObj in static_cast<NSArray *>(gval)) {
                    if (![gfObj isKindOfClass:[GarnetNativeFunction class]] ||
                        [(GarnetNativeFunction *)gfObj device] != self) {
                        if (error) {
                            *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                                       @"linkedFunctions.groups function must belong to this device");
                        }
                        return nil;
                    }
                    NSString *gen = [static_cast<GarnetNativeFunction *>(gfObj) gmEntryName];
                    if (!gen || gen.length == 0) {
                        if (error) {
                            *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                                       @"linkedFunctions.groups function missing entry name");
                        }
                        return nil;
                    }
                    members.emplace_back(gen.UTF8String);
                    [linkedFuncs addObject:gfObj];
                }
                if (!members.empty()) {
                    linkedGroups.emplace(std::string([(NSString *)gkey UTF8String]), std::move(members));
                }
            }
        }
    }
    if (!linkedFuncs && extTargets.empty() && descriptor.preloadedLibraries.count == 0 &&
        descriptor.binaryArchives.count > 0) {
        gm::native::ba::ArchiveEnv env;
        if ([GarnetNativeBinaryArchive gmArchiveEnvForCore:_core outEnv:env error:nil]) {
            gm::native::Sha256Digest key;
            if ([GarnetNativeBinaryArchive gmBuildComputeKeyForFunction:static_cast<GarnetNativeFunction *>(fn)
                                                             supportIcb:(descriptor.supportIndirectCommandBuffers ? YES : NO)
                                                                    env:env
                                                                 outKey:key]) {
                for (id archObj in descriptor.binaryArchives) {
                    if (![archObj isKindOfClass:[GarnetNativeBinaryArchive class]]) {
                        continue;
                    }
                    auto *arch = static_cast<GarnetNativeBinaryArchive *>(archObj);
                    if (arch.device != self) {
                        continue;
                    }
                    gm::native::ba::ArchiveComputePayload payload;
                    if ([arch gmLookupComputePayloadForKey:key outPayload:payload]) {
                        GarnetNativeComputePipelineState *pso = [[GarnetNativeComputePipelineState alloc]
                            initWithCore:_core
                                  device:self
                                function:static_cast<GarnetNativeFunction *>(fn)
           supportIndirectCommandBuffers:(descriptor.supportIndirectCommandBuffers ? YES : NO)
                          archivePayload:payload
                                   error:error];
                        [pso gmApplyDescriptor:descriptor];
                        return pso;
                    }
                }
            }
        }
    }
    GarnetNativeComputePipelineState *pso = [[GarnetNativeComputePipelineState alloc]
        initWithCore:_core
              device:self
            function:static_cast<GarnetNativeFunction *>(fn)
     linkedFunctions:linkedFuncs
linkedFunctionGroups:linkedGroups.empty() ? nullptr : &linkedGroups
externalLinkedTargets:extTargets.empty() ? nullptr : &extTargets
supportIndirectCommandBuffers:(descriptor.supportIndirectCommandBuffers ? YES : NO)
               error:error];
    [pso gmApplyDescriptor:descriptor];
    return pso;
}

- (nullable id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                             options:(MTLPipelineOption)options
                                          reflection:(MTLAutoreleasedComputePipelineReflection _Nullable * _Nullable)reflection
                                               error:(NSError * _Nullable * _Nullable)error {
    if (reflection) *reflection = nil;
    if (error) *error = nil;
    if (!descriptor) {
        if (error) *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                               @"compute pipeline descriptor is nil");
        return nil;
    }
    if (options & kReflectionOptions) {
        id pso = [self newComputePipelineStateWithDescriptor:descriptor options:(options & ~kReflectionOptions) reflection:nil error:error];
        if (!pso) return nil;
        id info = gm::native::mtl::compute_reflection(self, descriptor.computeFunction, descriptor.stageInputDescriptor, options, error);
        if (!info) return nil;
        [pso gmSetReflection:info];
        if (reflection) *reflection = info;
        return pso;
    }
    if (options & MTLPipelineOptionFailOnBinaryArchiveMiss) {
        id<MTLFunction> fn = descriptor.computeFunction;
        if (![fn isKindOfClass:[GarnetNativeFunction class]] ||
            (id)fn.device != self || fn.functionType != MTLFunctionTypeKernel) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"FailOnBinaryArchiveMiss: invalid computeFunction"];
            }
            return nil;
        }
        if (linked_functions_non_empty(descriptor.linkedFunctions) ||
            descriptor.preloadedLibraries.count > 0) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"FailOnBinaryArchiveMiss: linkedFunctions are unsupported in binary archives"];
            }
            return nil;
        }
        if (descriptor.binaryArchives.count == 0) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"FailOnBinaryArchiveMiss: no binaryArchives provided"];
            }
            return nil;
        }
        fn = (id<MTLFunction>)gm::native::mtl::function_with_stage_input(
            static_cast<GarnetNativeFunction *>(fn), descriptor.stageInputDescriptor, error);
        if (!fn) return nil;
        gm::native::ba::ArchiveEnv env;
        gm::native::Sha256Digest key;
        if (![GarnetNativeBinaryArchive gmArchiveEnvForCore:_core outEnv:env error:error] ||
            ![GarnetNativeBinaryArchive gmBuildComputeKeyForFunction:static_cast<GarnetNativeFunction *>(fn)
                                                          supportIcb:(descriptor.supportIndirectCommandBuffers ? YES : NO)
                                                                 env:env
                                                              outKey:key]) {
            if (error && !*error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"FailOnBinaryArchiveMiss: failed building compute key"];
            }
            return nil;
        }
        for (id archObj in descriptor.binaryArchives) {
            if (![archObj isKindOfClass:[GarnetNativeBinaryArchive class]]) {
                continue;
            }
            auto *arch = static_cast<GarnetNativeBinaryArchive *>(archObj);
            if (arch.device != self) {
                continue;
            }
            gm::native::ba::ArchiveComputePayload payload;
            if ([arch gmLookupComputePayloadForKey:key outPayload:payload]) {
                return [[GarnetNativeComputePipelineState alloc]
                    initWithCore:_core
                          device:self
                        function:static_cast<GarnetNativeFunction *>(fn)
   supportIndirectCommandBuffers:(descriptor.supportIndirectCommandBuffers ? YES : NO)
                  archivePayload:payload
                           error:error];
            }
        }
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"MTLPipelineOptionFailOnBinaryArchiveMiss: compute pipeline not found in binaryArchives"];
        }
        return nil;
    }
    return [self newComputePipelineStateWithDescriptor:descriptor error:error];
}

- (nullable id)newComputePipelineStateWithFunction:(id)computeFunction
                                             error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!_core || !_ready) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed,
                                       @"GarnetDevice is not initialized");
        }
        return nil;
    }
    if (!computeFunction || ![computeFunction isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                       @"computeFunction must be a valid GarnetNativeFunction");
        }
        return nil;
    }
    return [[GarnetNativeComputePipelineState alloc]
        initWithCore:_core
              device:self
            function:static_cast<GarnetNativeFunction *>(computeFunction)
               error:error];
}

- (nullable id)newComputePipelineStateWithFunction:(id)computeFunction
                                           options:(MTLPipelineOption)options
                                        reflection:(MTLAutoreleasedComputePipelineReflection _Nullable * _Nullable)reflection
                                             error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (reflection) {
        *reflection = nil;
    }
    if (options & kReflectionOptions) {
        id pso = [self newComputePipelineStateWithFunction:computeFunction error:error];
        if (!pso) return nil;
        id info = gm::native::mtl::compute_reflection(self, computeFunction, nil, options, error);
        if (!info) return nil;
        [pso gmSetReflection:info];
        if (reflection) *reflection = info;
        return pso;
    }
    return [self newComputePipelineStateWithFunction:computeFunction error:error];
}

/* -------------------------------------------------------------------------
 * Implemented pure-native Metal Texture, Sampler, DepthStencil, Render,
 * IOSurface, and Drawable factories.
 * ------------------------------------------------------------------------- */

- (nullable id)newTextureWithDescriptor:(id)descriptor {
    if (!_core || !_ready) {
        return nil;
    }
    /* Placement sparse textures (Metal 4) are unbacked until a queue maps heap tiles. */
    if ([descriptor respondsToSelector:@selector(placementSparsePageSize)]) {
        const NSInteger page = [[descriptor valueForKey:@"placementSparsePageSize"] integerValue];
        if (page)
            return [[GarnetNativeTexture alloc] initSparseWithCore:_core device:self descriptor:descriptor
                                                              heap:nil pageSize:page error:nil];
    }
    return [[GarnetNativeTexture alloc] initWithCore:_core
                                              device:self
                                          descriptor:descriptor
                                               error:nil];
}

- (nullable id)newTextureWithDescriptor:(id)descriptor
                              iosurface:(IOSurfaceRef)iosurface
                                  plane:(NSUInteger)plane {
    if (!_core || !_ready) {
        return nil;
    }
    return [[GarnetNativeTexture alloc] initWithCore:_core
                                              device:self
                                          descriptor:descriptor
                                           iosurface:iosurface
                                               plane:plane
                                               error:nil];
}

- (nullable id)newSamplerStateWithDescriptor:(id)descriptor {
    if (!_core || !_ready) {
        return nil;
    }
    return [[GarnetNativeSamplerState alloc] initWithCore:_core
                                                   device:self
                                               descriptor:descriptor
                                                    error:nil];
}

- (nullable id)newDepthStencilStateWithDescriptor:(id)descriptor {
    if (!_core || !_ready) {
        return nil;
    }
    return [[GarnetNativeDepthStencilState alloc] initWithDevice:self
                                                      descriptor:descriptor
                                                           error:nil];
}

- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor
                                              error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!_core || !_ready) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed,
                                       @"GarnetDevice is not initialized");
        }
        return nil;
    }
    descriptor = gm::native::mtl::own_render_descriptor(self, descriptor);
    if ([descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]]) {
        auto *rpd = static_cast<MTLRenderPipelineDescriptor *>(descriptor);
        if (!gm::native::mtl::validate_tess_render_descriptor(
                rpd, gm::native::mtl::is_current_process_window_server(), error)) {
            return nil;
        }
        if (!render_desc_has_linked_functions(rpd) && rpd.binaryArchives.count > 0) {
            gm::native::ba::ArchiveEnv env;
            gm::native::Sha256Digest key;
            if ([GarnetNativeBinaryArchive gmArchiveEnvForCore:_core outEnv:env error:nil] &&
                [GarnetNativeBinaryArchive gmBuildRenderKeyForDescriptor:rpd env:env outKey:key]) {
                for (id archObj in rpd.binaryArchives) {
                    if (![archObj isKindOfClass:[GarnetNativeBinaryArchive class]]) {
                        continue;
                    }
                    auto *arch = static_cast<GarnetNativeBinaryArchive *>(archObj);
                    if (arch.device != self) {
                        continue;
                    }
                    gm::native::ba::ArchiveRenderPayload payload;
                    if ([arch gmLookupRenderPayloadForKey:key outPayload:payload]) {
                        GarnetNativeRenderPipelineState *pso = [[GarnetNativeRenderPipelineState alloc]
                            initWithCore:_core
                                  device:self
                              descriptor:rpd
                          archivePayload:payload
                                   error:error];
                        [pso gmSetPipelineDescriptor:descriptor];
                        return pso;
                    }
                }
            }
        }
    }
    GarnetNativeRenderPipelineState *pso = [[GarnetNativeRenderPipelineState alloc] initWithCore:_core
                                                          device:self
                                                      descriptor:descriptor
                                                           error:error];
    [pso gmSetPipelineDescriptor:descriptor];
    return pso;
}

- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor
                                            options:(MTLPipelineOption)options
                                         reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable * _Nullable)reflection
                                              error:(NSError * _Nullable * _Nullable)error {
    if (reflection) {
        *reflection = nil;
    }
    if (error) {
        *error = nil;
    }
    descriptor = gm::native::mtl::own_render_descriptor(self, descriptor);
    if (options & kReflectionOptions) {
        id pso = [self newRenderPipelineStateWithDescriptor:descriptor options:(options & ~kReflectionOptions) reflection:nil error:error];
        if (!pso) return nil;
        id info = gm::native::mtl::render_reflection(self, descriptor, options, error);
        if (!info) return nil;
        [pso gmSetReflection:info];
        if (reflection) *reflection = info;
        return pso;
    }
    if (options & MTLPipelineOptionFailOnBinaryArchiveMiss) {
        if (!_core || !_ready || ![descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]]) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"FailOnBinaryArchiveMiss: invalid render pipeline descriptor"];
            }
            return nil;
        }
        auto *rpd = static_cast<MTLRenderPipelineDescriptor *>(descriptor);
        if (render_desc_has_linked_functions(rpd)) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"FailOnBinaryArchiveMiss: linkedFunctions are unsupported in binary archives"];
            }
            return nil;
        }
        if (rpd.binaryArchives.count == 0) {
            if (error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"FailOnBinaryArchiveMiss: no binaryArchives provided"];
            }
            return nil;
        }
        gm::native::ba::ArchiveEnv env;
        gm::native::Sha256Digest key;
        if (![GarnetNativeBinaryArchive gmArchiveEnvForCore:_core outEnv:env error:error] ||
            ![GarnetNativeBinaryArchive gmBuildRenderKeyForDescriptor:rpd env:env outKey:key]) {
            if (error && !*error) {
                *error = [GarnetNativeBinaryArchive
                    gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                                  detail:@"FailOnBinaryArchiveMiss: failed building render key"];
            }
            return nil;
        }
        for (id archObj in rpd.binaryArchives) {
            if (![archObj isKindOfClass:[GarnetNativeBinaryArchive class]]) {
                continue;
            }
            auto *arch = static_cast<GarnetNativeBinaryArchive *>(archObj);
            if (arch.device != self) {
                continue;
            }
            gm::native::ba::ArchiveRenderPayload payload;
            if ([arch gmLookupRenderPayloadForKey:key outPayload:payload]) {
                GarnetNativeRenderPipelineState *pso = [[GarnetNativeRenderPipelineState alloc]
                    initWithCore:_core
                          device:self
                      descriptor:rpd
                  archivePayload:payload
                           error:error];
                [pso gmSetPipelineDescriptor:descriptor];
                return pso;
            }
        }
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"MTLPipelineOptionFailOnBinaryArchiveMiss: render pipeline not found in binaryArchives"];
        }
        return nil;
    }
    return [self newRenderPipelineStateWithDescriptor:descriptor error:error];
}

- (nullable id)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
                                                options:(MTLPipelineOption)options
                                             reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable * _Nullable)reflection
                                                  error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(13.0)) {
    if (reflection) {
        *reflection = nil;
    }
    if (error) {
        *error = nil;
    }
    if (options & kReflectionOptions) {
        id pso = [self newRenderPipelineStateWithMeshDescriptor:descriptor options:(options & ~kReflectionOptions) reflection:nil error:error];
        if (!pso) return nil;
        id info = gm::native::mtl::render_reflection(self, descriptor, options, error);
        if (!info) return nil;
        [pso gmSetReflection:info];
        if (reflection) *reflection = info;
        return pso;
    }
    if (!_core || !_ready) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"device core unavailable for mesh pipeline");
        }
        return nil;
    }
    gm::native::mtl::MeshArchiveRequest request;
    request.failOnMiss = (options & MTLPipelineOptionFailOnBinaryArchiveMiss) != 0;
    GarnetNativeMeshRenderPipelineState *pso = [[GarnetNativeMeshRenderPipelineState alloc] initWithCore:_core
                                                              device:self
                                                          descriptor:descriptor
                                                             archive:&request
                                                               error:error];
    [pso gmSetPipelineDescriptor:descriptor];
    return pso;
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
                                         options:(MTLPipelineOption)options
                               completionHandler:(void (^)(id _Nullable, MTLRenderPipelineReflection * _Nullable, NSError * _Nullable))completionHandler API_AVAILABLE(macos(13.0)) {
    if (!completionHandler) return;
    id descriptorCopy = [descriptor copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLRenderPipelineReflection *refl = nil;
        id pso = [self newRenderPipelineStateWithMeshDescriptor:descriptorCopy
                                                        options:options
                                                     reflection:&refl
                                                          error:&err];
        completionHandler(pso, refl, err);
    });
}

- (nullable id)newRenderPipelineStateWithTileDescriptor:(id)descriptor
                                                options:(MTLPipelineOption)options
                                             reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable * _Nullable)reflection
                                                  error:(NSError * _Nullable * _Nullable)error {
    if (reflection) *reflection = nil;
    if (error) *error = nil;
    if (options & kReflectionOptions) {
        id pso = [self newRenderPipelineStateWithTileDescriptor:descriptor options:(options & ~kReflectionOptions) reflection:nil error:error];
        if (!pso) return nil;
        id info = gm::native::mtl::render_reflection(self, descriptor, options, error);
        if (!info) return nil;
        [pso gmSetReflection:info];
        if (reflection) *reflection = info;
        return pso;
    }
    if (!_core || !_ready) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"device core unavailable for tile pipeline");
        }
        return nil;
    }
    GarnetNativeTileRenderPipelineState *pso = [[GarnetNativeTileRenderPipelineState alloc] initWithCore:_core
                                                              device:self
                                                          descriptor:descriptor
                                                             options:options
                                                               error:error];
    [pso gmSetPipelineDescriptor:descriptor];
    return pso;
}

- (void)newRenderPipelineStateWithTileDescriptor:(id)descriptor
                                         options:(MTLPipelineOption)options
                               completionHandler:(void (^)(id _Nullable, MTLRenderPipelineReflection * _Nullable, NSError * _Nullable))completionHandler {
    if (!completionHandler) return;
    id descriptorCopy = [descriptor copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLRenderPipelineReflection *refl = nil;
        id pso = [self newRenderPipelineStateWithTileDescriptor:descriptorCopy
                                                        options:options
                                                     reflection:&refl
                                                          error:&err];
        completionHandler(pso, refl, err);
    });
}

- (nullable id)newDrawableWithIOSurface:(IOSurfaceRef)iosurface
                             descriptor:(id)descriptor
                                  layer:(nullable id)layer {
    if (!_core || !_ready || !iosurface) {
        return nil;
    }
    GarnetNativeTexture *tex =
        [[GarnetNativeTexture alloc] initWithCore:_core
                                           device:self
                                       descriptor:descriptor
                                        iosurface:iosurface
                                            plane:0
                                            error:nil];
    if (!tex) {
        return nil;
    }
    const NSUInteger drawID =
        static_cast<NSUInteger>(_core->nextDrawableID.fetch_add(1ull, std::memory_order_relaxed));
    return [[GarnetNativeDrawable alloc] initWithTexture:tex layer:layer drawableID:drawID];
}

/* -------------------------------------------------------------------------
 * Fail-closed unimplemented Metal selectors (never fake-success stubs).
 * ------------------------------------------------------------------------- */

- (nullable id)unsupportedSelector:(SEL)sel error:(NSError * _Nullable * _Nullable)error {
    if (_core) {
        _core->unsupportedCalls.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (error) {
        NSString *msg = [NSString stringWithFormat:
            @"UNSUPPORTED: selector -%@ is not implemented in the pure-native GarnetMetal M5 shell",
            NSStringFromSelector(sel)];
        *error = make_native_error(GMNativeMetalErrorUnsupported, msg);
    }
    return nil;
}

- (nullable id)newHeapWithDescriptor:(id)descriptor {
    if (!_core || !_ready) {
        return nil;
    }
    if ([descriptor isKindOfClass:MTLHeapDescriptor.class] &&
        ((MTLHeapDescriptor *)descriptor).type == MTLHeapTypeSparse) {
        NSError *spErr = nil;
        id heap = [[GarnetNativeSparseHeap alloc] initWithCore:_core device:self descriptor:descriptor error:&spErr];
        if (!heap) {
            NSLog(@"GarnetDevice: sparse heap creation failed: %@",
                  spErr.localizedDescription ?: @"unknown error");
        }
        return heap;
    }
    return [[GarnetNativeHeap alloc] initWithCore:_core
                                           device:self
                                       descriptor:descriptor
                                            error:nil];
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length
                                            options:(MTLResourceOptions)options {
    (void)options;
    uint64_t sz = 0ull, al = 256ull;
    gm::native::mtl::compute_heap_buffer_size_and_align(static_cast<uint64_t>(length), sz, al);
    MTLSizeAndAlign res = {static_cast<NSUInteger>(sz), static_cast<NSUInteger>(al)};
    return res;
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(id)descriptor {
    MTLSizeAndAlign zero = {0, 0};
    if (!_core || !_ready || !descriptor || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
        return zero;
    }
    MTLTextureDescriptor *td = static_cast<MTLTextureDescriptor *>(descriptor);
    gm::native::mtl::TexDescInput in;
    in.texture_type = static_cast<uint64_t>(td.textureType);
    in.pixel_format = static_cast<uint32_t>(td.pixelFormat);
    in.width = static_cast<uint64_t>(td.width);
    in.height = static_cast<uint64_t>(td.height);
    in.depth = static_cast<uint64_t>(td.depth);
    in.mipmap_levels = static_cast<uint64_t>(td.mipmapLevelCount);
    in.array_length = static_cast<uint64_t>(td.arrayLength);
    in.sample_count = static_cast<uint64_t>(td.sampleCount);
    in.storage_mode = static_cast<uint64_t>(td.storageMode);
    in.cpu_cache = static_cast<uint64_t>(td.cpuCacheMode);
    in.usage = static_cast<uint64_t>(td.usage);

    gm::native::mtl::ValidatedTexDesc vdesc;
    std::string err;
    if (gm::native::mtl::validate_texture_desc(in, _core->memoryLimits.dedicated, vdesc, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return zero;
    }
    const uint32_t rowAlign = vdesc.prefer_linear ? gm::native::mtl::kGfx12LinearRowAlign : 1u;
    gm::native::mtl::LinearTexLayout ll;
    if (gm::native::mtl::compute_linear_texture_layout(vdesc, rowAlign, ll, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return zero;
    }
    uint64_t sz = ll.total_bytes;
    uint64_t align = vdesc.prefer_linear ? 4096ull : 65536ull;
    if (_core->surfaceCtxReady) {
        gm::native::NativeTextureDesc sd;
        sd.texture_type = static_cast<gm::native::TextureType>(static_cast<uint32_t>(vdesc.texture_type));
        sd.pixel_format = static_cast<gm::native::PixelFormat>(vdesc.pixel_format);
        sd.width = vdesc.width;
        sd.height = vdesc.height;
        sd.depth = vdesc.depth;
        sd.mipmap_levels = vdesc.mipmap_levels;
        sd.array_length = vdesc.array_length;
        sd.sample_count = vdesc.sample_count;
        sd.linear = vdesc.prefer_linear;
        sd.allow_dcc = false; /* Mixed MTLHeap backing BO never sets PTE.DCC */
        gm::native::NativeSurfaceLayout sl;
        if (_core->surfaceCtx.compute_layout(sd, sl, err) && sl.valid) {
            sz = std::max<uint64_t>(sz, sl.total_size);
            align = std::max<uint64_t>(align, sl.alignment ? sl.alignment : 4096ull);
        }
    }
    const uint64_t alignedSz = ((sz + align - 1ull) / align) * align;
    MTLSizeAndAlign res = {static_cast<NSUInteger>(std::max<uint64_t>(alignedSz, align)),
                           static_cast<NSUInteger>(align)};
    return res;
}

/* SkyLight / WindowServer alignment selectors (docs/INVARIANTS.md). */
- (NSUInteger)iosurfaceTextureAlignmentBytes {
    return static_cast<NSUInteger>(gm::native::mtl::native_iosurface_texture_alignment_bytes(false));
}

- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes {
    return static_cast<NSUInteger>(gm::native::mtl::native_iosurface_texture_alignment_bytes(true));
}

- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    const auto *traits = gm::native::mtl::lookup_mtl_format_traits(static_cast<uint32_t>(format));
    const uint32_t bpe = traits ? static_cast<uint32_t>(traits->bpe) : 0u;
    return static_cast<NSUInteger>(gm::native::mtl::native_min_linear_texture_alignment_for_bpe(bpe));
}

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format {
    const auto *traits = gm::native::mtl::lookup_mtl_format_traits(static_cast<uint32_t>(format));
    const uint32_t bpe = traits ? static_cast<uint32_t>(traits->bpe) : 0u;
    return static_cast<NSUInteger>(gm::native::mtl::native_min_texture_buffer_alignment_for_bpe(bpe));
}

- (NSUInteger)minLinearTexturePitchAlignmentForDescriptor:(id)desc
                                        mustMatchExactly:(NSUInteger *)mustMatchExactly {
    if (mustMatchExactly) {
        *mustMatchExactly = 0u;
    }
    MTLPixelFormat pf = MTLPixelFormatBGRA8Unorm;
    if (desc && [desc respondsToSelector:@selector(pixelFormat)]) {
        pf = [(MTLTextureDescriptor *)desc pixelFormat];
    }
    return [self minimumLinearTextureAlignmentForPixelFormat:pf];
}

- (nullable id)newEvent {
    if (!_core || !_ready) {
        return nil;
    }
    return [[GarnetNativeEvent alloc] initWithDevice:self initialValue:0ull];
}

- (nullable id)newSharedEvent {
    if (!_core || !_ready) {
        return nil;
    }
    return [[GarnetNativeSharedEvent alloc] initWithDevice:self initialValue:0ull];
}

- (nullable id)newFence {
    if (!_core || !_ready) {
        return nil;
    }
    return [[GarnetNativeFence alloc] initWithDevice:self];
}

- (nullable id)newIOFileHandleWithURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error {
    if (!_core || !_ready || !gm::native::io::native_io_queue_enabled(std::getenv("GARNET_NATIVE_IO_QUEUE"))) {
        return [self unsupportedSelector:_cmd error:error];
    }
    return [[GarnetNativeIOFileHandle alloc] initWithDevice:self
                                                        url:url
                                          compressionMethod:RDNA4IO_COMP_NONE
                                                 compressed:NO
                                                      error:error];
}

- (nullable id)newIOFileHandleWithURL:(NSURL *)url
                    compressionMethod:(NSInteger)compressionMethod
                                error:(NSError * _Nullable * _Nullable)error {
    if (!_core || !_ready || !gm::native::io::native_io_queue_enabled(std::getenv("GARNET_NATIVE_IO_QUEUE"))) {
        return [self unsupportedSelector:_cmd error:error];
    }
    return [[GarnetNativeIOFileHandle alloc] initWithDevice:self
                                                        url:url
                                          compressionMethod:compressionMethod
                                                 compressed:YES
                                                      error:error];
}

- (nullable id)newIOHandleWithURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error {
    return [self newIOFileHandleWithURL:url error:error];
}

- (nullable id)newIOHandleWithURL:(NSURL *)url
                compressionMethod:(NSInteger)compressionMethod
                            error:(NSError * _Nullable * _Nullable)error {
    return [self newIOFileHandleWithURL:url compressionMethod:compressionMethod error:error];
}

- (nullable id)newIOCommandQueueWithDescriptor:(id)descriptor
                                         error:(NSError * _Nullable * _Nullable)error {
    if (!_core || !_ready || !gm::native::io::native_io_queue_enabled(std::getenv("GARNET_NATIVE_IO_QUEUE"))) {
        return [self unsupportedSelector:_cmd error:error];
    }
    return [[GarnetNativeIOCommandQueue alloc] initWithCore:_core
                                                     device:self
                                                 descriptor:descriptor
                                                      error:error];
}

- (BOOL)supportsBinaryArchives {
    if (!_core || !_ready) {
        return NO;
    }
    return gm::native::ba::native_supports_binary_archives(
               gm::native::mtl::is_current_process_window_server(),
               std::getenv("GARNET_NATIVE_BINARY_ARCHIVE"))
               ? YES
               : NO;
}

- (nullable id)newBinaryArchiveWithDescriptor:(id)descriptor
                                        error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (![self supportsBinaryArchives]) {
        if (error) {
            *error = [GarnetNativeBinaryArchive
                gmBinaryArchiveError:MTLBinaryArchiveErrorCompilationFailure
                              detail:@"binary archives are disabled on this device/process"];
        }
        return nil;
    }
    return [[GarnetNativeBinaryArchive alloc] initWithCore:_core
                                                    device:self
                                                descriptor:descriptor
                                                     error:error];
}

- (nullable id)newIndirectCommandBufferWithDescriptor:(id)descriptor
                                      maxCommandCount:(NSUInteger)maxCount
                                              options:(NSUInteger)options {
    if (!_core || !_ready) {
        return nil;
    }
    return [[GarnetNativeIndirectCommandBuffer alloc] initWithCore:_core
                                                             device:self
                                                         descriptor:descriptor
                                                    maxCommandCount:maxCount
                                                            options:options
                                                              error:nil];
}

- (nullable id)newAccelerationStructureWithSize:(NSUInteger)size {
    if (!_core || !_ready || size == 0 ||
        !gm::native::rt::native_rt_enabled(std::getenv("GARNET_NATIVE_RT"))) {
        return nil;
    }
    return [[GarnetNativeAccelerationStructure alloc] initWithCore:_core
                                                            device:self
                                                              size:size
                                                             error:nil];
}

- (nullable id)newAccelerationStructureWithDescriptor:(id)descriptor {
    if (!_core || !_ready || ![descriptor isKindOfClass:MTLAccelerationStructureDescriptor.class] ||
        !gm::native::rt::native_rt_enabled(std::getenv("GARNET_NATIVE_RT"))) {
        return nil;
    }
    const MTLAccelerationStructureSizes sizes =
        [self accelerationStructureSizesWithDescriptor:static_cast<MTLAccelerationStructureDescriptor *>(descriptor)];
    if (sizes.accelerationStructureSize == 0) {
        return nil;
    }
    return [self newAccelerationStructureWithSize:sizes.accelerationStructureSize];
}

- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmDeviceCore {
    return _core;
}

- (nullable id)newLibraryWithSource:(NSString *)source
                            options:(nullable id)options
                              error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    return [self gmCompileLibraryWithSource:source options:options error:error];
}

@end
