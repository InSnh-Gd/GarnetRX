# macOS-only build and signing hooks (active only when host_machine.system() == 'darwin').
# Delegates kernel extensions, GarnetMetal.bundle, Garnet.app, and AMFIAnchor signing
# to their canonical build rules while propagating Meson SSOT options (chips, LTO, CA dir).

prog_make = find_program('make', required: true)
prog_bash = find_program('bash', required: true)
prog_swift = find_program('swift', required: false)

macos_stage = garnet_build_root / 'macos'
chips_arg = 'CHIPS=' + ' '.join(garnet_chips)
embed_fw_arg = garnet_embed_fw ? 'GARNET_EMBED_FW=1' : 'GARNET_EMBED_FW=0'
metal_opt_baseline = garnet_lto == 'none' ? '1' : '0'

# Kernel extensions: always built without LTO and without hardware FP/SIMD
# (see garnet_kernel_nofp_args in root meson.build).
run_target(
  'garnet-kext',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet',
    chips_arg,
    embed_fw_arg,
    'GARNET_BOOTKC_LATEBIND=1',
    'BUILD=' + (macos_stage / 'garnet-kext'),
    'all',
    'check-kernel-fp',
    'check-dml21-kernel',
  ],
)

run_target(
  'garnet-accel-kext',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-accel',
    'GARNET_BOOTKC_LATEBIND=1',
    'BUILD=' + (macos_stage / 'garnet-accel-kext'),
    'all',
  ],
)

run_target(
  'garnet-pci-compat-kext',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-pci-compat',
    'BUILD=' + (macos_stage / 'garnet-pci-compat-kext'),
    'all',
  ],
)

run_target(
  'garnet-hdau',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-hdau',
    'GARNET_BOOTKC_LATEBIND=1',
    'BUILD=' + (macos_stage / 'garnet-hdau'),
    'all',
  ],
)

run_target(
  'garnet-smc',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-smc',
    'BUILD=' + (macos_stage / 'garnet-smc'),
    'all',
  ],
)

# Pure-Rust metal2vulkan-runtime (libgarnet_m2vrt.dylib, ABI v2).
# Requires GARNET_M2V_SRC in the environment (fails closed if unset).
run_target(
  'garnet-m2vrt',
  command: [
    prog_bash,
    garnet_src_root / 'tools/rdna4/build-m2vrt.sh',
    macos_stage / 'm2vrt',
  ],
  env: {
    'GARNET_OPT_BASELINE': metal_opt_baseline,
    'GARNET_LTO_MODE': garnet_lto_rust_mode,
    'GARNET_PGO': garnet_pgo,
  },
)

# GarnetMetal.bundle: honors garnet_lto (thin/full/none) and x86-64-v3 policy.
run_target(
  'garnet-metal-bundle',
  command: [
    prog_bash,
    garnet_src_root / 'src/garnet-metal/build.sh',
  ],
  env: {
    'GARNET_METAL_OUT': macos_stage / 'garnet-metal',
    'GARNET_OPT_BASELINE': metal_opt_baseline,
    'GARNET_LTO_MODE': garnet_lto_env_mode,
  },
)

# Pure-native static-link GarnetMetal.bundle (zero libvtn / zero RADV / zero m2vrt).
# Requires GARNET_MESA_SRC, GARNET_MESA_BUILD_DIR, and GARNET_NATIVEMETAL_SRC in the environment.
native_metal_env = {
  'GARNET_OPT_BASELINE': metal_opt_baseline,
  'GARNET_LTO_MODE': garnet_lto_env_mode,
}
if garnet_sign_ca_dir != ''
  native_metal_env += {'GARNET_SIGN_CA_DIR': garnet_sign_ca_dir}
endif

run_target(
  'garnet-native-metal',
  command: [
    prog_bash,
    garnet_src_root / 'tools/rdna4/build-native-metal.sh',
    '--out-dir', macos_stage / 'garnet-native-metal',
  ],
  env: native_metal_env,
)

run_target(
  'garnet-uma-sampling',
  command: [
    prog_bash,
    garnet_src_root / 'src/garnet-metal/tests/run-metal-test.sh',
    '--iokit',
    '--build-only',
    'test-uma-sampling',
    macos_stage / 'uma-sampling',
  ],
)

run_target(
  'garnet-native-tools',
  command: [
    prog_bash,
    garnet_src_root / 'tools/rdna4/build-native-tools.sh',
    macos_stage / 'native-tools',
  ],
  env: {
    'GARNET_OPT_BASELINE': metal_opt_baseline,
  },
)

# Garnet.app + garnetctl (Swift CLI + SwiftUI app).
run_target(
  'garnet-app',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-app',
    'BUILD=' + (macos_stage / 'garnet-app'),
    'all',
  ],
)

if prog_swift.found()
  test(
    'garnet-core-swift-tests',
    prog_swift,
    args: ['run', '--package-path', garnet_src_root / 'src/garnet-app', 'GarnetCoreTests'],
    suite: ['macos', 'swift'],
  )
endif

# Userspace audio HAL driver, OpenCL ICD, video decoders, and Zink OpenGL stack.
run_target(
  'garnet-display-audio-driver',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-display-audio',
    'GARNET_OPT_BASELINE=' + metal_opt_baseline,
    'BUILD=' + (macos_stage / 'display-audio'),
    'bundle',
  ],
)

run_target(
  'garnet-opencl-lib',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-opencl',
    'GARNET_OPT_BASELINE=' + metal_opt_baseline,
    'BUILD=' + (macos_stage / 'opencl'),
    'lib',
  ],
)

# VideoToolbox Vulkan Video library (requires VK_INCLUDE in environment).
run_target(
  'garnet-vt',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-vt',
    'GARNET_OPT_BASELINE=' + metal_opt_baseline,
    'BUILD=' + (macos_stage / 'vt'),
    'all',
  ],
)

# AppleGVA -> VCN5 Vulkan Video bundle (honors VK_INCLUDE / RADV_LIB from environment).
run_target(
  'garnet-va-gva',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-va-gva',
    'GARNET_OPT_BASELINE=' + metal_opt_baseline,
    'BUILD=' + (macos_stage / 'va-gva'),
    'bundle',
  ],
)

# MediaExtension AV1/VP9 decoder appex (requires VK_INCLUDE in environment).
media_ext_cmd = [
  prog_make,
  '-C', garnet_src_root / 'src/garnet-media-ext',
  'BUILD=' + (macos_stage / 'media-ext'),
]
if garnet_sign_ca_dir != ''
  media_ext_cmd += ['GARNET_SIGN_CA_DIR=' + garnet_sign_ca_dir]
endif
media_ext_cmd += ['appex']

run_target(
  'garnet-media-ext',
  command: media_ext_cmd,
)

# OpenGL 4.6 / GLES 3.2 Zink stack (requires GARNET_MESA_SRC and GARNET_GLFW_SRC in environment).
zink_gl_env = {}
if garnet_sign_ca_dir != ''
  zink_gl_env += {
    'SIGN': '1',
    'GARNET_SIGN_CA_DIR': garnet_sign_ca_dir,
  }
endif

run_target(
  'garnet-zink-gl',
  command: [
    prog_bash,
    garnet_src_root / 'tools/rdna4/build-zink-gl.sh',
    '--out-dir', macos_stage / 'zink-gl',
  ],
  env: zink_gl_env,
)

# AMFIAnchor signing hook (requires explicit -Dgarnet_sign_ca_dir=<path>).
if garnet_sign_ca_dir != ''
  run_target(
    'garnet-sign-metal-bundle',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      garnet_sign_ca_dir,
      macos_stage / 'garnet-metal/GarnetMetal.bundle',
    ],
  )
  run_target(
    'garnet-sign-display-audio',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      garnet_sign_ca_dir,
      macos_stage / 'display-audio/GarnetDisplayAudio.driver',
    ],
  )
  run_target(
    'garnet-sign-opencl-lib',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      garnet_sign_ca_dir,
      macos_stage / 'opencl/libgarnetopencl.dylib',
    ],
  )
  run_target(
    'garnet-sign-va-gva',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      garnet_sign_ca_dir,
      macos_stage / 'va-gva/GarnetVADriver.bundle',
    ],
  )
  run_target(
    'garnet-sign-vt',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      garnet_sign_ca_dir,
      macos_stage / 'vt/libgarnetvt.dylib',
    ],
  )
  run_target(
    'garnet-sign-media-ext',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      '--entitlements',
      garnet_src_root / 'src/garnet-media-ext/GarnetVideoDecoder.entitlements',
      garnet_sign_ca_dir,
      macos_stage / 'media-ext/GarnetVideoDecoder.appex',
    ],
  )
  run_target(
    'garnet-sign-zink-gl',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      garnet_sign_ca_dir,
      macos_stage / 'zink-gl/GarnetZinkGLDriver.bundle',
    ],
  )
  run_target(
    'garnet-sign-m2vrt',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      garnet_sign_ca_dir,
      macos_stage / 'm2vrt/target/x86_64-apple-darwin/release/libgarnet_m2vrt.dylib',
    ],
  )
endif
