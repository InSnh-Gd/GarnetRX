// macOS: xcrun clang -arch x86_64 -fobjc-arc -Wall -Wextra -Werror -framework Foundation native-bundle-check.m -o native-bundle-check
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int fail(int code, NSString *message) {
    fprintf(stderr, "FAIL[%d]: %s\n", code, message.UTF8String);
    return code;
}

static int verifyDylibExports(NSString *file, const char **requiredSymbols,
                              const char **forbiddenSymbols, BOOL checkM2vrtAbi) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSError *error = nil;
    NSDictionary *attributes = [fm attributesOfItemAtPath:file.stringByResolvingSymlinksInPath error:&error];
    if (![attributes[NSFileType] isEqual:NSFileTypeRegular] || ![fm isReadableFileAtPath:file])
        return fail(3, [NSString stringWithFormat:@"required readable regular file missing: %@", file]);
    void *handle = dlopen(file.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
    if (!handle) return fail(4, [NSString stringWithFormat:@"dlopen(RTLD_NOW) %@: %s", file, dlerror()]);
    printf("PASS dlopen(RTLD_NOW): %s\n", file.fileSystemRepresentation);
    for (const char **name = requiredSymbols; *name; ++name) {
        dlerror();
        void *symbol = dlsym(handle, *name);
        const char *detail = dlerror();
        if (detail || !symbol)
            return fail(4, [NSString stringWithFormat:@"dlsym %@ %s: %s", file, *name,
                           detail ?: "NULL symbol address"]);
        Dl_info origin = {0};
        if (!dladdr(symbol, &origin) || !origin.dli_fname ||
            ![[NSString stringWithUTF8String:origin.dli_fname].stringByResolvingSymlinksInPath
              isEqualToString:file.stringByResolvingSymlinksInPath])
            return fail(4, [NSString stringWithFormat:@"symbol %s is not defined by %@", *name, file]);
        printf("PASS export: %s\n", *name);
        if (checkM2vrtAbi && strcmp(*name, "gm2vrt_abi_version") == 0) {
            uint32_t abi = ((uint32_t (*)(void))symbol)();
            if (abi != 2) return fail(4, [NSString stringWithFormat:@"m2vrt ABI expected 2, got %u", abi]);
            printf("PASS m2vrt ABI: %u\n", abi);
        }
    }
    if (forbiddenSymbols) {
        for (const char **bad = forbiddenSymbols; *bad; ++bad) {
            dlerror();
            if (dlsym(handle, *bad) != NULL) {
                return fail(4, [NSString stringWithFormat:@"forbidden retired symbol %s exported by %@",
                               *bad, file]);
            }
        }
    }
    return 0;
}

static int checkBundle(const char *argument, const char *radvArgument, BOOL requirePureNative) {
    NSString *path = [[NSString alloc] initWithUTF8String:argument];
    if (!path.length) return fail(2, @"bundle path is empty or is not valid UTF-8");
    if (!path.isAbsolutePath)
        path = [NSFileManager.defaultManager.currentDirectoryPath stringByAppendingPathComponent:path];
    path = path.stringByStandardizingPath.stringByResolvingSymlinksInPath;
    NSFileManager *fm = NSFileManager.defaultManager;
    BOOL directory = NO;
    if (![fm fileExistsAtPath:path isDirectory:&directory])
        return fail(3, [NSString stringWithFormat:@"bundle path does not exist: %@", path]);
    if (!directory) return fail(3, [NSString stringWithFormat:@"bundle path is not a directory: %@", path]);

    NSString *plistPath = [path stringByAppendingPathComponent:@"Contents/Info.plist"];
    NSError *error = nil;
    NSData *data = [NSData dataWithContentsOfFile:plistPath options:0 error:&error];
    if (!data) return fail(3, [NSString stringWithFormat:@"cannot read %@: %@", plistPath, error]);
    id info = [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable
                                                      format:NULL error:&error];
    if (![info isKindOfClass:NSDictionary.class])
        return fail(3, [NSString stringWithFormat:@"invalid bundle plist %@ (expected dictionary): %@",
                       plistPath, error ?: @"wrong root type"]);
    NSDictionary *expected = @{@"CFBundleExecutable": @"GarnetMetal", @"CFBundlePackageType": @"BNDL",
                              @"CFBundleIdentifier": @"org.garnet.metal", @"NSPrincipalClass": @"GarnetDevice"};
    for (NSString *key in expected) {
        if (![info[key] isEqual:expected[key]])
            return fail(3, [NSString stringWithFormat:@"%@: %@ expected %@, got %@",
                           plistPath, key, expected[key], info[key] ?: @"<missing>"]);
    }
    NSBundle *bundle = [NSBundle bundleWithPath:path];
    NSString *executable = [path stringByAppendingPathComponent:@"Contents/MacOS/GarnetMetal"];
    if (!bundle || ![bundle.executablePath.stringByResolvingSymlinksInPath
                     isEqualToString:executable.stringByResolvingSymlinksInPath])
        return fail(3, [NSString stringWithFormat:@"NSBundle cannot resolve expected executable: %@", executable]);
    NSString *radvFile = [path stringByAppendingPathComponent:@"Contents/Resources/libvulkan_radeon.dylib"];
    NSString *m2vrtFile = [path stringByAppendingPathComponent:@"Contents/Resources/libgarnet_m2vrt.dylib"];
    NSString *retiredXlateFile = [path stringByAppendingPathComponent:@"Contents/Resources/libgarnetxlate.dylib"];
    if ([fm fileExistsAtPath:retiredXlateFile] ||
        [fm attributesOfItemAtPath:retiredXlateFile error:nil] != nil) {
        return fail(3, [NSString stringWithFormat:@"forbidden retired libgarnetxlate.dylib present in bundle: %@",
                       retiredXlateFile]);
    }
    {
        NSDictionary *execAttrs = [fm attributesOfItemAtPath:executable.stringByResolvingSymlinksInPath error:&error];
        if (![execAttrs[NSFileType] isEqual:NSFileTypeRegular] || ![fm isReadableFileAtPath:executable])
            return fail(3, [NSString stringWithFormat:@"required readable regular file missing: %@", executable]);
    }
    BOOL hasBundledRadv = [fm fileExistsAtPath:radvFile] || [fm attributesOfItemAtPath:radvFile error:nil] != nil;
    BOOL hasBundledM2vrt = [fm fileExistsAtPath:m2vrtFile] || [fm attributesOfItemAtPath:m2vrtFile error:nil] != nil;
    if (requirePureNative && (hasBundledRadv || hasBundledM2vrt)) {
        return fail(3, [NSString stringWithFormat:@"pure-native GarnetMetal.bundle forbids bundled Vulkan/m2vrt dylibs in %@",
                       path]);
    }
    if (hasBundledRadv != hasBundledM2vrt) {
        return fail(3, [NSString stringWithFormat:@"inconsistent legacy bundle state in %@ (libvulkan_radeon=%d libgarnet_m2vrt=%d)",
                       path, hasBundledRadv ? 1 : 0, hasBundledM2vrt ? 1 : 0]);
    }

    // A renamed MoltenVK also exports the ICD entry point and recurses through this Metal device.
    const char *radvSymbols[] = {"vk_icdGetInstanceProcAddr", "radv_darwin_set_service_class",
        "radv_darwin_get_argument_limits_v1", "radv_darwin_buffer_copy",
        "radv_darwin_buffer_fill", "radv_darwin_buffer_wait", NULL};
    const char *m2vrtSymbols[] = {
        "gm2vrt_abi_version", "gm2vrt_last_error",
        "gm2vrt_clear_last_error", "gm2vrt_bytes_free",
        "gm2vrt_instance_create", "gm2vrt_device_create",
        "gm2vrt_device_query_caps", "gm2vrt_compute_plan_threads",
        "gm2vrt_mtl4_compiler_create", "gm2vrt_mtl4_compiler_supports_gpl",
        "gm2vrt_shader_profile_fingerprint", "gm2vrt_shader_inspect_air",
        "gm2vrt_air_module_create", "gm2vrt_air_module_destroy",
        "gm2vrt_shader_translate_stage", "gm2vrt_shader_translate_stage_modules",
        "gm2vrt_shader_translate_matmul2d", "gm2vrt_shader_translate_render",
        "gm2vrt_shader_translate_render_linked", "gm2vrt_shader_translate_render_modules",
        "gm2vrt_shader_specialize_spirv",
        "gm2vrt_desc_texture_word", "gm2vrt_desc_bicubic_texels",
        "gm2vrt_desc_int_channels", "gm2vrt_desc_sampler_word",
        "gm2vrt_rt_pipeline_profile", "gm2vrt_rt_lower_raygen", "gm2vrt_rt_lower_stage",
        "gm2vrt_pipeline_profile_fingerprint", "gm2vrt_pipeline_variant_digest",
        "gm2vrt_pipeline_compile_compute", "gm2vrt_pipeline_compile_tile",
        "gm2vrt_pipeline_compile_render", "gm2vrt_pipeline_compile_mesh",
        NULL
    };
    const char *forbiddenM2vrtSymbols[] = {
        "garnetx_abi_version", "garnetx_free",
        "garnetx_v4_translate_stage", "garnetx_v5_abi_version",
        NULL
    };
    if (hasBundledRadv && hasBundledM2vrt) {
        int rc = verifyDylibExports(radvFile, radvSymbols, NULL, NO);
        if (rc != 0) return rc;
        rc = verifyDylibExports(m2vrtFile, m2vrtSymbols, forbiddenM2vrtSymbols, YES);
        if (rc != 0) return rc;
    } else {
        printf("PASS pure-native GarnetMetal.bundle (zero bundled Vulkan/m2vrt)\n");
    }
    if (radvArgument && radvArgument[0]) {
        NSString *standaloneRadv = [[NSString alloc] initWithUTF8String:radvArgument];
        if (!standaloneRadv.length) return fail(2, @"standalone RADV path is empty or invalid UTF-8");
        if (!standaloneRadv.isAbsolutePath)
            standaloneRadv = [fm.currentDirectoryPath stringByAppendingPathComponent:standaloneRadv];
        standaloneRadv = standaloneRadv.stringByStandardizingPath.stringByResolvingSymlinksInPath;
        int rc = verifyDylibExports(standaloneRadv, radvSymbols, NULL, NO);
        if (rc != 0) return rc;
    }
    error = nil;
    if (![bundle loadAndReturnError:&error])
        return fail(4, [NSString stringWithFormat:@"NSBundle load %@: %@", path, error]);
    printf("PASS NSBundle load: %s\n", path.fileSystemRepresentation);
    Class device = objc_lookUpClass("GarnetDevice");
    const char *image = device ? class_getImageName(device) : NULL;
    if (!image || ![[NSString stringWithUTF8String:image].stringByResolvingSymlinksInPath
                   isEqualToString:executable.stringByResolvingSymlinksInPath])
        return fail(5, @"GarnetDevice is missing or belongs to a different executable");
    Class superclass = class_getSuperclass(device);
    if (!superclass || strcmp(class_getName(superclass), "MTLIOAccelDevice") != 0)
        return fail(5, [NSString stringWithFormat:@"GarnetDevice superclass expected MTLIOAccelDevice, got %s",
                       superclass ? class_getName(superclass) : "<none>"]);
    printf("PASS class: GarnetDevice : MTLIOAccelDevice (from bundle executable)\n");
    const char *protocols[] = {"MTLDevice", "MTLDeviceSPI"};
    for (NSUInteger i = 0; i < sizeof(protocols) / sizeof(protocols[0]); ++i) {
        Protocol *protocol = objc_getProtocol(protocols[i]);
        if (!protocol || !class_conformsToProtocol(device, protocol))
            return fail(5, [NSString stringWithFormat:@"GarnetDevice lacks protocol %s", protocols[i]]);
        printf("PASS protocol: %s\n", protocols[i]);
    }
    const char *selectors[] = {"initWithAcceleratorPort:", "newCommandQueue",
                              "newBufferWithLength:options:", "newTextureWithDescriptor:"};
    unsigned count = 0;
    Method *methods = class_copyMethodList(device, &count);
    for (NSUInteger i = 0; i < sizeof(selectors) / sizeof(selectors[0]); ++i) {
        BOOL found = NO;
        for (unsigned j = 0; j < count; ++j)
            if (strcmp(sel_getName(method_getName(methods[j])), selectors[i]) == 0) found = YES;
        if (!found) {
            free(methods);
            return fail(5, [NSString stringWithFormat:@"GarnetDevice lacks own implementation of -%s", selectors[i]]);
        }
        printf("PASS implemented selector (not invoked): -%s\n", selectors[i]);
    }
    free(methods);
    puts("PASS load-only verification; no device instantiated; GPU/Metal execution not tested.");
    return 0;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        const char *bundlePath = NULL;
        const char *radvPath = NULL;
        BOOL requirePureNative = NO;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--help") == 0) {
                printf("Usage: %s [--pure-native] [--radv /path/to/libvulkan_radeon.dylib] /path/to/GarnetMetal.bundle\n"
                       "Load-only verifier; no accelerator or device is created.\n", argv[0]);
                return 0;
            } else if (strcmp(argv[i], "--pure-native") == 0) {
                requirePureNative = YES;
            } else if (strcmp(argv[i], "--radv") == 0) {
                if (i + 1 >= argc || !argv[i + 1][0]) {
                    fprintf(stderr, "--radv requires a non-empty path.\n");
                    return 2;
                }
                radvPath = argv[++i];
            } else if (argv[i][0] == '-') {
                fprintf(stderr, "Unknown option: %s\n", argv[i]);
                return 2;
            } else if (!bundlePath) {
                bundlePath = argv[i];
            } else {
                fprintf(stderr, "Expected exactly one bundle path; unexpected argument: %s\n", argv[i]);
                return 2;
            }
        }
        if (!bundlePath || !bundlePath[0]) {
            fprintf(stderr, "Usage: %s [--pure-native] [--radv /path/to/libvulkan_radeon.dylib] /path/to/GarnetMetal.bundle\n"
                    "Load-only verifier; no accelerator or device is created.\n"
                    "Exit: 0=verified, 2=usage, 3=invalid path/bundle, 4=load/export/ABI, 5=class contract.\n",
                    argv[0]);
            return 2;
        }
        @try { return checkBundle(bundlePath, radvPath, requirePureNative); }
        @catch (NSException *exception) {
            return fail(4, [NSString stringWithFormat:@"Objective-C exception %@: %@", exception.name, exception.reason]);
        }
    }
}
