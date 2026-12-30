/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * garnet-shader-prewarm.m - Local post-install shader precompilation tool.
 *
 * Compiles a bounded high-value first-launch shader corpus on the active local
 * Garnet GPU via Metal (newLibraryWithSource: -> compute/render PSO creation)
 * directly into the read-only system GRBA v4 prewarm cache directory
 * (/Library/Application Support/Garnet/cache/pso-prewarm by default).
 *
 * Respects GARNET_SKIP_SHADER_PREWARM=1 and cleanly defers (exit 0) when the
 * Garnet GPU driver is not yet active (e.g. fresh install prior to reboot).
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "garnet_shader_prewarm_plan.h"

static const char *kDefaultPrewarmCacheDir =
    "/Library/Application Support/Garnet/cache/pso-prewarm";

static uint64_t monotonic_ms(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) {
        mach_timebase_info(&tb);
    }
    uint64_t t = mach_absolute_time();
    return (t * (uint64_t)tb.numer) / ((uint64_t)tb.denom * 1000000ull);
}

static uint64_t current_rss_bytes(void) {
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  (task_info_t)&info, &count) == KERN_SUCCESS) {
        return (uint64_t)info.resident_size;
    }
    return 0ull;
}

static BOOL garnet_driver_service_active(void) {
    static const char *kServiceNames[] = {
        "GarnetDriver",
        "GarnetAccelerator",
        "AMDGarnetAccelerator",
    };
    for (size_t i = 0; i < sizeof(kServiceNames) / sizeof(kServiceNames[0]); ++i) {
        CFMutableDictionaryRef match = IOServiceMatching(kServiceNames[i]);
        if (!match) continue;
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
        if (svc != IO_OBJECT_NULL) {
            IOObjectRelease(svc);
            return YES;
        }
    }
    return NO;
}

static id<MTLDevice> select_garnet_metal_device(void) {
    NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
    for (id<MTLDevice> dev in devices) {
        NSString *name = dev.name ?: @"";
        if ([name rangeOfString:@"Garnet" options:NSCaseInsensitiveSearch].location != NSNotFound ||
            [name rangeOfString:@"RDNA 4" options:NSCaseInsensitiveSearch].location != NSNotFound ||
            [name rangeOfString:@"Radeon RX 90" options:NSCaseInsensitiveSearch].location != NSNotFound) {
            return dev;
        }
    }
    id<MTLDevice> def = MTLCreateSystemDefaultDevice();
    if (def && !def.isLowPower) {
        return def;
    }
    return nil;
}

static MTLPixelFormat map_pixel_format(GarnetPrewarmPixelFormat pf) {
    switch (pf) {
        case GARNET_PREWARM_PF_BGRA8_UNORM:  return MTLPixelFormatBGRA8Unorm;
        case GARNET_PREWARM_PF_BGRA8_SRGB:   return MTLPixelFormatBGRA8Unorm_sRGB;
        case GARNET_PREWARM_PF_RGBA16_FLOAT: return MTLPixelFormatRGBA16Float;
        case GARNET_PREWARM_PF_RGB10A2:      return MTLPixelFormatRGB10A2Unorm;
        case GARNET_PREWARM_PF_NONE:
        default:                             return MTLPixelFormatBGRA8Unorm;
    }
}

static void emit_result(BOOL jsonMode,
                        const char *status,
                        const char *reason,
                        const char *cacheDir,
                        const char *deviceName,
                        size_t planned,
                        size_t compiled,
                        size_t failed,
                        size_t stoppedBudget,
                        uint64_t elapsedMs,
                        uint64_t peakRssBytes) {
    uint64_t peakRssMb = peakRssBytes / (1024ull * 1024ull);
    if (jsonMode) {
        NSDictionary *obj = @{
            @"status" : [NSString stringWithUTF8String:status ?: "unknown"],
            @"reason" : [NSString stringWithUTF8String:reason ?: ""],
            @"cacheDir" : [NSString stringWithUTF8String:cacheDir ?: ""],
            @"device" : [NSString stringWithUTF8String:deviceName ?: ""],
            @"planned" : @(planned),
            @"compiled" : @(compiled),
            @"failed" : @(failed),
            @"skippedByBudget" : @(stoppedBudget),
            @"elapsedMs" : @(elapsedMs),
            @"peakRssMiB" : @(peakRssMb),
        };
        NSData *data = [NSJSONSerialization dataWithJSONObject:obj
                                                       options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                         error:nil];
        if (data) {
            fwrite(data.bytes, 1, data.length, stdout);
            fputc('\n', stdout);
            return;
        }
    }
    printf("garnet-shader-prewarm status=%s planned=%zu compiled=%zu failed=%zu skipped_budget=%zu elapsed_ms=%llu peak_rss_mib=%llu",
           status ?: "unknown", planned, compiled, failed, stoppedBudget,
           (unsigned long long)elapsedMs, (unsigned long long)peakRssMb);
    if (deviceName && deviceName[0]) {
        printf(" device=\"%s\"", deviceName);
    }
    if (cacheDir && cacheDir[0]) {
        printf(" cache_dir=\"%s\"", cacheDir);
    }
    if (reason && reason[0]) {
        printf(" reason=\"%s\"", reason);
    }
    printf("\n");
}

static void print_usage(void) {
    fprintf(stderr,
            "Usage: garnet-shader-prewarm [--cache-dir <abs-path>] [--max-seconds <N>]\n"
            "                             [--max-memory-mb <N>] [--category <all|meta|ui|compute>]\n"
            "                             [--dry-run] [--json]\n");
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        const char *envDir = getenv("GARNET_PSO_PREWARM_DIR");
        const char *cacheDir = (envDir && envDir[0]) ? envDir : kDefaultPrewarmCacheDir;
        GarnetPrewarmBudget budget;
        garnet_prewarm_default_budget(&budget);
        BOOL dryRun = NO;
        BOOL jsonMode = NO;

        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
                print_usage();
                return 0;
            } else if (strcmp(argv[i], "--dry-run") == 0) {
                dryRun = YES;
            } else if (strcmp(argv[i], "--json") == 0) {
                jsonMode = YES;
            } else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
                cacheDir = argv[++i];
            } else if (strcmp(argv[i], "--max-seconds") == 0 && i + 1 < argc) {
                long sec = strtol(argv[++i], NULL, 10);
                if (sec <= 0) {
                    fprintf(stderr, "garnet-shader-prewarm: invalid --max-seconds\n");
                    return 2;
                }
                budget.max_wall_time_ms = (uint64_t)sec * 1000ull;
            } else if (strcmp(argv[i], "--max-memory-mb") == 0 && i + 1 < argc) {
                long mb = strtol(argv[++i], NULL, 10);
                if (mb <= 0) {
                    fprintf(stderr, "garnet-shader-prewarm: invalid --max-memory-mb\n");
                    return 2;
                }
                budget.max_memory_bytes = (uint64_t)mb * 1024ull * 1024ull;
            } else if (strcmp(argv[i], "--category") == 0 && i + 1 < argc) {
                uint32_t mask = 0u;
                if (!garnet_prewarm_parse_category(argv[++i], &mask)) {
                    fprintf(stderr, "garnet-shader-prewarm: invalid --category (expected all|meta|ui|compute)\n");
                    return 2;
                }
                budget.category_mask = mask;
            } else {
                fprintf(stderr, "garnet-shader-prewarm: unknown argument: %s\n", argv[i]);
                print_usage();
                return 2;
            }
        }

        if (!cacheDir || cacheDir[0] != '/') {
            fprintf(stderr, "garnet-shader-prewarm: --cache-dir must be an absolute path\n");
            return 2;
        }

        garnet_prewarm_clamp_budget(&budget, &budget);
        size_t totalCorpus = 0u;
        const GarnetPrewarmItem *corpus = garnet_prewarm_corpus(&totalCorpus);
        size_t *indices = (size_t *)calloc(totalCorpus ? totalCorpus : 1u, sizeof(size_t));
        if (!indices) return 1;
        size_t planned = garnet_prewarm_select_indices(&budget, indices, totalCorpus);

        const char *skipEnv = getenv("GARNET_SKIP_SHADER_PREWARM");
        if (skipEnv && skipEnv[0] == '1' && skipEnv[1] == '\0') {
            emit_result(jsonMode, "skipped", "GARNET_SKIP_SHADER_PREWARM=1",
                        cacheDir, "", planned, 0, 0, 0, 0, current_rss_bytes());
            free(indices);
            return 0;
        }

        if (dryRun) {
            emit_result(jsonMode, "dry-run", "planned corpus without GPU compilation",
                        cacheDir, "", planned, 0, 0, 0, 0, current_rss_bytes());
            free(indices);
            return 0;
        }

        /* Configure GarnetMetal.bundle to persist compiled PSOs into the V4 prewarm directory
         * before initializing any MTLDevice in this process. */
        setenv("GARNET_PSO_PREWARM_DIR", cacheDir, 1);
        setenv("GARNET_PSO_PREWARM_WRITE", "1", 1);
        /* A hit in this user's own cache would end the lookup before the entry reaches the shared directory. */
        setenv("GARNET_NATIVE_DISK_CACHE", "0", 1);
        /* The installer runs this as root, and the bundle turns root processes away unless they ask. */
        setenv("GARNET_ALLOW", "1", 1);

        BOOL driverActive = garnet_driver_service_active();
        id<MTLDevice> device = driverActive ? select_garnet_metal_device() : nil;
        GarnetPrewarmDecision decision =
            garnet_prewarm_decide(skipEnv, driverActive ? true : false, device != nil);
        if (decision != GARNET_PREWARM_DECISION_RUN) {
            const char *reason =
                (decision == GARNET_PREWARM_DECISION_DEFER_NO_DRIVER)
                    ? "Garnet GPU driver is not active yet (reboot required before local prewarm)"
                    : "No active Garnet Metal device available";
            emit_result(jsonMode, "deferred", reason, cacheDir, "",
                        planned, 0, 0, 0, 0, current_rss_bytes());
            free(indices);
            return 0;
        }

        const char *devName = device.name.UTF8String ?: "unknown";
        uint64_t startMs = monotonic_ms();
        uint64_t peakRss = current_rss_bytes();
        size_t compiled = 0u;
        size_t failed = 0u;
        size_t skippedBudget = 0u;
        const char *stopReasonStr = "";

        MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
        for (size_t i = 0u; i < planned; ++i) {
            uint64_t elapsedMs = monotonic_ms() - startMs;
            uint64_t rss = current_rss_bytes();
            if (rss > peakRss) peakRss = rss;
            GarnetPrewarmStopReason stop =
                garnet_prewarm_watchdog_should_stop(elapsedMs, rss, &budget);
            if (stop != GARNET_PREWARM_STOP_NONE) {
                skippedBudget = planned - i;
                stopReasonStr = (stop == GARNET_PREWARM_STOP_WALL_TIME)
                                    ? "wall-time budget reached"
                                    : "memory budget reached";
                break;
            }

            const GarnetPrewarmItem *item = &corpus[indices[i]];
            @autoreleasepool {
                NSError *err = nil;
                NSString *src = [NSString stringWithUTF8String:item->msl_source];
                id<MTLLibrary> lib = [device newLibraryWithSource:src options:opts error:&err];
                if (!lib) {
                    ++failed;
                    continue;
                }
                if (item->kind == GARNET_PREWARM_KIND_COMPUTE) {
                    NSString *fnName = [NSString stringWithUTF8String:item->compute_fn];
                    id<MTLFunction> fn = [lib newFunctionWithName:fnName];
                    if (!fn) {
                        ++failed;
                        continue;
                    }
                    id<MTLComputePipelineState> cps =
                        [device newComputePipelineStateWithFunction:fn error:&err];
                    if (cps) {
                        ++compiled;
                    } else {
                        ++failed;
                    }
                } else {
                    NSString *vsName = [NSString stringWithUTF8String:item->vertex_fn];
                    NSString *fsName = [NSString stringWithUTF8String:item->fragment_fn];
                    id<MTLFunction> vs = [lib newFunctionWithName:vsName];
                    id<MTLFunction> fs = [lib newFunctionWithName:fsName];
                    if (!vs || !fs) {
                        ++failed;
                        continue;
                    }
                    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
                    rpd.vertexFunction = vs;
                    rpd.fragmentFunction = fs;
                    rpd.colorAttachments[0].pixelFormat = map_pixel_format(item->pixel_format);
                    if (item->blend_mode != GARNET_PREWARM_BLEND_NONE) {
                        rpd.colorAttachments[0].blendingEnabled = YES;
                        rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
                        rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
                        rpd.colorAttachments[0].sourceRGBBlendFactor =
                            (item->blend_mode == GARNET_PREWARM_BLEND_PREMUL)
                                ? MTLBlendFactorOne
                                : MTLBlendFactorSourceAlpha;
                        rpd.colorAttachments[0].destinationRGBBlendFactor =
                            MTLBlendFactorOneMinusSourceAlpha;
                        rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
                        rpd.colorAttachments[0].destinationAlphaBlendFactor =
                            MTLBlendFactorOneMinusSourceAlpha;
                    }
                    id<MTLRenderPipelineState> rps =
                        [device newRenderPipelineStateWithDescriptor:rpd error:&err];
                    if (rps) {
                        ++compiled;
                    } else {
                        ++failed;
                    }
                }
            }
        }

        uint64_t totalMs = monotonic_ms() - startMs;
        uint64_t endRss = current_rss_bytes();
        if (endRss > peakRss) peakRss = endRss;
        const char *status = (skippedBudget > 0u) ? "partial" : "ok";
        emit_result(jsonMode, status, stopReasonStr, cacheDir, devName,
                    planned, compiled, failed, skippedBudget, totalMs, peakRss);
        free(indices);
        return 0;
    }
}
