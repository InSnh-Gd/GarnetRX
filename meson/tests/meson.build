# Offline CI guard checks and native host ASan+UBSan test suites.

# ---------------------------------------------------------------------------
# 1. Static / CI guard tests
# ---------------------------------------------------------------------------
test(
  'ci-fast',
  py3,
  args: [garnet_src_root / 'tools/ci/check-all.py', '--ci-fast'],
  workdir: garnet_src_root,
  suite: ['ci'],
)

test(
  'sync-version-tests',
  py3,
  args: [garnet_src_root / 'tools/build/tests/test-sync-version.py'],
  workdir: garnet_src_root,
  suite: ['ci', 'version'],
)

test(
  'objc-direct-guard',
  py3,
  args: [
    garnet_src_root / 'tools/rdna4/check-objc-direct.py',
    garnet_src_root / 'src/garnet-metal',
  ],
  workdir: garnet_src_root,
  suite: ['ci', 'metal'],
)

test(
  'kext-kpi-tests',
  py3,
  args: [garnet_src_root / 'tools/ci/test_verify_kext_kpi.py'],
  workdir: garnet_src_root,
  suite: ['ci', 'kext'],
)

# ---------------------------------------------------------------------------
# 2. src/garnet-accel/tests
# ---------------------------------------------------------------------------
accel_test_defs = [
  '-DBRING_ROOT="' + garnet_src_root + '"',
  '-DACCEL_ROOT="' + (garnet_src_root / 'src/garnet-accel') + '"',
]

accel_host_test = executable(
  'garnet-accel-host-test',
  files('../../src/garnet-accel/tests/host_test.cpp'),
  include_directories: inc_accel_src,
  cpp_args: garnet_host_test_cpp_args + accel_test_defs,
  link_args: garnet_host_test_link_args,
)

accel_latebind_test = executable(
  'garnet-accel-latebind-test',
  files('../../src/garnet-accel/tests/accel_latebind_test.cpp'),
  include_directories: inc_accel_src,
  cpp_args: garnet_host_test_cpp_args + accel_test_defs,
  link_args: garnet_host_test_link_args,
)

test('accel-host', accel_host_test, suite: ['host', 'accel'])
test('accel-latebind', accel_latebind_test, suite: ['host', 'accel'])
test(
  'accel-layout-paths',
  py3,
  args: [garnet_src_root / 'src/garnet-accel/tests/layout_paths_test.py'],
  workdir: garnet_src_root / 'src/garnet-accel/tests',
  suite: ['host', 'accel'],
)

# ---------------------------------------------------------------------------
# 3. src/garnet-opencl
# ---------------------------------------------------------------------------
opencl_probe_test = executable(
  'garnet-opencl-probe-test',
  files(
    '../../src/garnet-opencl/tests/test-opencl-probe.c',
    '../../src/garnet-opencl/garnet_cl_compiler.c',
  ),
  include_directories: inc_opencl,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
)
test('opencl-probe', opencl_probe_test, suite: ['host', 'opencl'])

if has_vulkan_headers and prog_spirv_as.found()
  opencl_darwin_defs = garnet_host_system == 'darwin' ? ['-D_DARWIN_C_SOURCE'] : []
  opencl_lib_test = shared_library(
    'garnetopencl_test',
    files(
      '../../src/garnet-opencl/garnet_cl_icd.c',
      '../../src/garnet-opencl/garnet_cl_vk.c',
      '../../src/garnet-opencl/garnet_cl_compiler.c',
      '../../src/garnet-opencl/garnet_cl_runtime.c',
      '../../src/garnet-opencl/garnet_cl_mem.c',
      '../../src/garnet-opencl/garnet_cl_program.c',
      '../../src/garnet-opencl/garnet_cl_optional.c',
    ),
    include_directories: inc_opencl,
    override_options: ['b_lundef=false'],
    c_args: garnet_host_test_c_args + garnet_vk_c_args + ['-DGARNET_OPENCL_TEST_CLSPV_LOOKUP', '-fvisibility=hidden'] + opencl_darwin_defs,
    link_args: garnet_host_test_link_args,
    dependencies: [dep_dl, dep_threads],
  )
  opencl_mock_vk = shared_library(
    'mock_radv_vk_test',
    files('../../src/garnet-opencl/tests/mock_vulkan_icd.c'),
    include_directories: inc_opencl,
    override_options: ['b_lundef=false'],
    c_args: garnet_host_test_c_args + garnet_vk_c_args + ['-fvisibility=hidden'] + opencl_darwin_defs,
    link_args: garnet_host_test_link_args,
    dependencies: [dep_dl, dep_threads],
  )
  opencl_spv = custom_target(
    'opencl-vec-add-spv',
    input: files('../../src/garnet-opencl/tests/vec_add_scale.spvasm'),
    output: 'vec_add_scale.spv',
    command: [prog_spirv_as, '--target-env', 'vulkan1.2', '@INPUT@', '-o', '@OUTPUT@'],
  )
  opencl_spv_fixtures = []
  foreach fixture_name : [
    'wg_spec', 'wg_fixed', 'local_args',
    'ndrange', 'offset_spec', 'num_groups',
    'region_only', 'reflect', 'reflect_refused', 'reflect_reqd',
    'caps', 'caps_missing', 'reflect_sampler', 'reflect_sampler_mask',
  ]
    opencl_spv_fixtures += custom_target(
      'opencl-' + fixture_name.replace('_', '-') + '-spv',
      input: files('../../src/garnet-opencl/tests/' + fixture_name + '.spvasm'),
      output: fixture_name + '.spv',
      command: [prog_spirv_as, '--target-env', 'vulkan1.2', '@INPUT@', '-o', '@OUTPUT@'],
    )
  endforeach
  opencl_icd_test = executable(
    'garnet-opencl-icd-test',
    files('../../src/garnet-opencl/tests/test-opencl-icd.c'),
    include_directories: inc_opencl,
    c_args: garnet_host_test_c_args + garnet_vk_c_args + opencl_darwin_defs,
    link_args: garnet_host_test_link_args,
    link_with: opencl_lib_test,
    dependencies: [dep_dl, dep_m, dep_threads],
  )
  opencl_mock_clspv = custom_target(
    'opencl-mock-clspv',
    input: opencl_spv,
    output: 'mock_clspv.sh',
    command: [
      py3,
      '-c',
      '''import pathlib, sys
spv = pathlib.Path(sys.argv[1]).resolve()
out = pathlib.Path(sys.argv[2])
q = chr(34)
lines = [
    "#!/usr/bin/env bash",
    "set -euo pipefail",
    "dst=",
    "offsets=0",
    "regions=0",
    "wide=0",
    "while [ $# -gt 0 ]; do",
    f"  if [ {q}$1{q} = -o ]; then dst=$2; shift 2; else",
    f"    if [ {q}$1{q} = -global-offset ]; then offsets=1; fi",
    f"    if [ {q}$1{q} = -cl-arm-non-uniform-work-group-size ]; then regions=1; fi",
    f"    if [ {q}$1{q} = -long-vector ]; then wide=1; fi",
    "    shift",
    "  fi",
    "done",
    f"[ {q}$offsets{q} = 1 ] || {{ echo 'mock clspv: global offsets not enabled'; exit 1; }}",
    f"[ {q}$regions{q} = 1 ] || {{ echo 'mock clspv: region offsets not enabled'; exit 1; }}",
    f"[ {q}$wide{q} = 1 ] || {{ echo 'mock clspv: 8 and 16-component vectors not enabled'; exit 1; }}",
    f"cp {q}{spv}{q} {q}$dst{q}",
]
out.write_text(chr(10).join(lines) + chr(10), encoding="utf-8")
out.chmod(0o755)
''',
      '@INPUT@',
      '@OUTPUT@',
    ],
  )
  test(
    'opencl-icd',
    opencl_icd_test,
    args: [opencl_spv.full_path(), opencl_mock_clspv.full_path(), meson.current_build_dir()],
    depends: [opencl_mock_vk, opencl_spv, opencl_mock_clspv] + opencl_spv_fixtures,
    env: {
      'GARNET_OPENCL_VK_ICD': opencl_mock_vk.full_path(),
      'GARNET_MOCK_VK_NAME': 'Garnet Simulated Compute GPU',
      'GARNET_MOCK_VK_CUS': '48',
      'GARNET_MOCK_VK_TIMESTAMP_PERIOD_NS': '0.4',
    },
    suite: ['host', 'opencl'],
  )
endif

# ---------------------------------------------------------------------------
# 4. src/garnet-display-audio
# ---------------------------------------------------------------------------
display_audio_core_test = executable(
  'garnet-display-audio-core-test',
  files(
    '../../src/garnet-display-audio/tests/test_display_audio_core.c',
    '../../src/garnet-display-audio/garnet_display_audio_core.c',
  ),
  include_directories: inc_display_audio,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
  dependencies: [dep_m],
)
test('display-audio-core', display_audio_core_test, suite: ['host', 'audio'])

if garnet_host_system == 'linux'
  # --wrap=malloc conflicts with ASan's allocator interceptor, so this binary runs unsanitized.
  display_audio_zero_alloc_test = executable(
    'garnet-display-audio-zero-alloc-test',
    files(
      '../../src/garnet-display-audio/tests/test_display_audio_core.c',
      '../../src/garnet-display-audio/garnet_display_audio_core.c',
    ),
    include_directories: inc_display_audio,
    c_args: garnet_host_test_base_args + ['-DGARNET_TEST_WRAP_ALLOC'],
    link_args: [
      '-Wl,--wrap=malloc',
      '-Wl,--wrap=calloc',
      '-Wl,--wrap=realloc',
      '-Wl,--wrap=free',
    ],
    dependencies: [dep_m],
  )
  test('display-audio-zero-alloc', display_audio_zero_alloc_test, suite: ['host', 'audio'])
endif

# ---------------------------------------------------------------------------
# 5. src/garnet-afmf
# ---------------------------------------------------------------------------
afmf_policy_test = executable(
  'garnet-afmf-policy-test',
  files('../../src/garnet-afmf/tests/test_afmf_policy.c'),
  include_directories: inc_afmf,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
  dependencies: [dep_m],
)
test('afmf-policy', afmf_policy_test, suite: ['host', 'afmf'])

afmf_shaders_test = executable(
  'garnet-afmf-shaders-test',
  files('../../src/garnet-afmf/tests/test_afmf_shaders.c'),
  include_directories: inc_afmf,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
)
test(
  'afmf-shaders',
  afmf_shaders_test,
  args: [meson.current_build_dir()],
  suite: ['host', 'afmf'],
)

if has_vk_layer_header
  afmf_layer_test = executable(
    'garnet-afmf-layer-test',
    files(
      '../../src/garnet-afmf/tests/test_afmf_layer.c',
      '../../src/garnet-afmf/garnet_afmf_layer.c',
      '../../src/garnet-fx/garnet_plugin_host.c',
    ),
    include_directories: [inc_afmf, inc_fx, inc_sdk],
    c_args: garnet_host_test_c_args + garnet_vk_c_args,
    link_args: garnet_host_test_link_args,
    dependencies: [dep_dl, dep_m, dep_threads],
  )
  test('afmf-layer', afmf_layer_test, suite: ['host', 'afmf'])
endif

# ---------------------------------------------------------------------------
# 6. src/garnet-gl
# ---------------------------------------------------------------------------
gl_platform_defs = garnet_host_system == 'darwin' ? ['-D_DARWIN_C_SOURCE'] : []
gl_platform_deps = garnet_host_system == 'darwin' ? [dependency('appleframeworks', modules: ['CoreFoundation'])] : [dep_dl]

# Binary name must match the whitelist fixture basename in test_gl_denylist.c.
gl_denylist_test = executable(
  'test_gl_denylist',
  files(
    '../../src/garnet-gl/tests/test_gl_denylist.c',
    '../../src/garnet-gl/garnet_gl_denylist.c',
    '../../src/garnet-gl/libGLzink.c',
  ),
  include_directories: inc_gl,
  override_options: ['c_std=c99'],
  c_args: garnet_host_test_c_args + gl_platform_defs + ['-DGARNET_GLZINK_TEST_EXPORTS'],
  link_args: garnet_host_test_link_args,
  dependencies: [dep_m, dep_threads] + gl_platform_deps,
)
test('gl-denylist', gl_denylist_test, suite: ['host', 'gl'])

if garnet_host_system == 'linux'
  gl_cli_test = executable(
    'garnet-gl-test-check',
    files('../../src/garnet-gl/garnet_gl_test.c'),
    include_directories: inc_gl,
    override_options: ['c_std=c99'],
    c_args: garnet_host_test_c_args,
    link_args: garnet_host_test_link_args,
    dependencies: [dep_dl],
  )
  test('gl-test-cli-help', gl_cli_test, args: ['--help'], suite: ['host', 'gl'])
endif

# ---------------------------------------------------------------------------
# 7. src/garnet-fx/tests
# ---------------------------------------------------------------------------
fx_frame_pacing_test = executable(
  'garnet-fx-frame-pacing-test',
  files('../../src/garnet-fx/tests/test-frame-pacing.c'),
  include_directories: inc_fx,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
)
test('fx-frame-pacing', fx_frame_pacing_test, suite: ['host', 'fx'])

fx_fsr3_shaders_test = executable(
  'garnet-fx-fsr3-shaders-test',
  files('../../src/garnet-fx/tests/test-fsr3-shaders.c'),
  include_directories: inc_fx,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
)
test('fx-fsr3-shaders', fx_fsr3_shaders_test, suite: ['host', 'fx'])

fx_plugins_dir = meson.current_build_dir() / 'fx-plugins'
fx_plugin_tmp_dir = meson.current_build_dir() / 'fx-plugin-tmp'

fx_plugin_bundle_stamp = custom_target(
  'garnet-fx-plugin-bundle-stage',
  input: garnet_fx_template_plugin,
  output: 'fx-plugin-bundle.stamp',
  command: [
    py3,
    garnet_src_root / 'meson/stage_fx_plugin.py',
    '--lib',
    '@INPUT@',
    '--plugins-dir',
    fx_plugins_dir,
    '--tmp-dir',
    fx_plugin_tmp_dir,
    '--stamp',
    '@OUTPUT@',
  ],
)

fx_plugin_system_test = executable(
  'garnet-fx-plugin-system-test',
  files(
    '../../src/garnet-fx/tests/test-plugin-system.c',
    '../../src/garnet-fx/garnet_plugin_host.c',
  ),
  include_directories: [inc_fx, inc_sdk],
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
  dependencies: [dep_dl, dep_threads],
)
test(
  'fx-plugin-system',
  fx_plugin_system_test,
  args: [fx_plugins_dir, fx_plugin_tmp_dir],
  depends: [fx_plugin_bundle_stamp],
  suite: ['host', 'fx'],
)

if has_vulkan_headers
  fx_image_plan_test = executable(
    'garnet-fx-image-plan-test',
    files('../../src/garnet-fx/tests/test-image-plan.c'),
    include_directories: inc_fx,
    c_args: garnet_host_test_c_args + garnet_vk_c_args,
    link_args: garnet_host_test_link_args,
  )
  test('fx-image-plan', fx_image_plan_test, suite: ['host', 'fx'])
endif

# ---------------------------------------------------------------------------
# 8. src/garnet-pci-compat
# ---------------------------------------------------------------------------
pci_bar_compat_test = executable(
  'garnet-pci-bar-compat-test',
  files('../../src/garnet-pci-compat/tests/pci_bar_compat_test.cpp'),
  include_directories: inc_pci_compat_src,
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
)
test('pci-bar-compat', pci_bar_compat_test, suite: ['host', 'pci-compat'])

# ---------------------------------------------------------------------------
# 9. shared/latebind
# ---------------------------------------------------------------------------
latebind_contract_test = executable(
  'test_latebind_contract',
  files('../../shared/latebind/tests/test_latebind_contract.cpp'),
  include_directories: inc_shared_latebind,
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
)
test('test_latebind_contract', latebind_contract_test, suite: ['host', 'latebind'])

# ---------------------------------------------------------------------------
# 10. tools/emu/rdna4 (virtual RDNA 4 hardware & multi-display stress suites)
# ---------------------------------------------------------------------------
emu_rdna4_c_args = garnet_host_test_c_args + ['-Wshadow']

emu_rdna4_lib = static_library(
  'garnet_rdna4_emu_test',
  files(
    '../../tools/emu/rdna4/rdna4_pci_rom.c',
    '../../tools/emu/rdna4/rdna4_psp_smu.c',
    '../../tools/emu/rdna4/rdna4_gmc_iommu.c',
    '../../tools/emu/rdna4/rdna4_mes_ring.c',
    '../../tools/emu/rdna4/rdna4_dcn4.c',
    '../../tools/emu/rdna4/rdna4_vcn5_hdau.c',
    '../../tools/emu/rdna4/rdna4_emu_device.c',
    '../../src/dcn41/dcn41_hdmi_frl.c',
  ),
  include_directories: [inc_emu_rdna4, inc_emu_qemu, inc_dcn41],
  c_args: emu_rdna4_c_args,
)

emu_qemu_mock_lib = static_library(
  'garnet_rdna4_qemu_mock_test',
  files('../../tools/emu/qemu/garnet_rdna4_qemu.c'),
  include_directories: [inc_emu_rdna4, inc_emu_qemu, inc_dcn41],
  c_args: emu_rdna4_c_args + ['-DGARNET_QEMU_CI_MOCK'],
)

emu_core_test = executable(
  'garnet-emu-rdna4-core-test',
  files('../../tools/emu/rdna4/tests/test_emu_core.c'),
  include_directories: [inc_emu_rdna4, inc_emu_qemu, inc_dcn41, inc_garnet_dcn],
  c_args: emu_rdna4_c_args,
  link_args: garnet_host_test_link_args,
  link_with: [emu_qemu_mock_lib, emu_rdna4_lib],
)
test('emu-rdna4-core', emu_core_test, suite: ['host', 'emu'])

emu_multidisplay_test = executable(
  'garnet-emu-rdna4-multidisplay-test',
  files('../../tools/emu/rdna4/tests/test_multidisplay_stress.cpp'),
  include_directories: [inc_emu_rdna4, inc_garnet_src, inc_garnet_dcn, inc_dcn41],
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
  link_with: [emu_rdna4_lib],
)
test('emu-rdna4-multidisplay-stress', emu_multidisplay_test, suite: ['host', 'emu'])

emu_topology_matrix_test = executable(
  'garnet-emu-rdna4-topology-matrix-test',
  files(
    '../../tools/emu/rdna4/tests/test_topology_matrix.cpp',
    '../../src/garnet/src/amd/amdgpu_asic.cpp',
  ),
  include_directories: [inc_emu_rdna4, inc_garnet_src, inc_garnet_dcn, inc_dcn41],
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
  link_with: [emu_rdna4_lib],
)
test('emu-rdna4-topology-matrix', emu_topology_matrix_test, suite: ['host', 'emu'])

emu_qemu_device_test = executable(
  'garnet-emu-qemu-device-test',
  files('../../tools/emu/qemu/test_qemu_device.c'),
  include_directories: [inc_emu_rdna4, inc_emu_qemu, inc_dcn41],
  c_args: emu_rdna4_c_args + ['-DGARNET_QEMU_CI_MOCK'],
  link_args: garnet_host_test_link_args,
  link_with: [emu_qemu_mock_lib, emu_rdna4_lib],
)
test('emu-qemu-device', emu_qemu_device_test, suite: ['host', 'emu', 'qemu'])

# ---------------------------------------------------------------------------
# 11. src/garnet/v030 & v030_kern_wire_test
# ---------------------------------------------------------------------------
v030_foundations_test = executable(
  'garnet-v030-foundations-test',
  files('../../src/garnet/v030/test_v030_foundations.cpp'),
  include_directories: [inc_garnet_v030],
  override_options: ['cpp_std=c++20'],
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
)
test('v030-foundations', v030_foundations_test, suite: ['host', 'v030'])

v030_kern_wire_test = executable(
  'garnet-v030-kern-wire-test',
  files(
    '../../src/garnet/tests/v030_kern_wire_test.cpp',
    '../../src/garnet/src/amd/amdgpu_asic.cpp',
  ),
  include_directories: [inc_garnet_src, inc_garnet_amd, inc_garnet_dcn, inc_dcn41, inc_garnet_hosttest_shim],
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
)
test('v030-kern-wire', v030_kern_wire_test, suite: ['host', 'v030'])

psp_ta_test = executable(
  'garnet-psp-ta-test',
  files(
    '../../src/garnet/tests/psp_ta_test.cpp',
    '../../src/garnet/src/amd/amdgpu_asic.cpp',
  ),
  include_directories: [inc_garnet_src, inc_garnet_amd, inc_garnet_hosttest_shim],
  cpp_args: garnet_host_test_cpp_args + ['-Wframe-larger-than=2048'],
  link_args: garnet_host_test_link_args,
)
test('psp-ta', psp_ta_test, suite: ['host', 'v030', 'psp'])

dcn41_hdcp_test = executable(
  'garnet-dcn41-hdcp-test',
  files('../../src/garnet/tests/dcn41_hdcp_test.cpp'),
  include_directories: [inc_garnet_src, inc_garnet_amd, inc_garnet_hosttest_shim],
  cpp_args: garnet_host_test_cpp_args + ['-Wframe-larger-than=2048'],
  link_args: garnet_host_test_link_args,
)
test('dcn41-hdcp', dcn41_hdcp_test, suite: ['host', 'v030', 'dcn'])

dcn41_hdcp_hw_test = executable(
  'garnet-dcn41-hdcp-hw-test',
  files(
    '../../src/garnet/tests/dcn41_hdcp_hw_test.cpp',
    '../../src/garnet/src/dcn/dcn41_hdcp_hw.cpp',
  ),
  include_directories: [inc_garnet_src, inc_garnet_amd, inc_garnet_hosttest_shim],
  cpp_args: garnet_host_test_cpp_args + ['-Wframe-larger-than=2048'],
  link_args: garnet_host_test_link_args,
)
test('dcn41-hdcp-hw', dcn41_hdcp_hw_test, suite: ['host', 'v030', 'dcn'])

dcn_hdr_refwhite_test = executable(
  'garnet-dcn-hdr-refwhite-test',
  files('../../src/garnet/tests/dcn_hdr_refwhite_test.cpp'),
  include_directories: [inc_garnet_src, inc_garnet_amd, inc_garnet_dcn, inc_garnet_hosttest_shim],
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
)
test('dcn-hdr-refwhite', dcn_hdr_refwhite_test, suite: ['host', 'v030', 'dcn'])

dcn41_ddc_ci_test = executable(
  'garnet-dcn41-ddc-ci-test',
  files(
    '../../src/garnet/tests/dcn41_ddc_ci_test.cpp',
    '../../src/dcn41/dcn41_allow.c',
  ),
  include_directories: [inc_garnet_src, inc_garnet_amd, inc_garnet_dcn, inc_dcn41, inc_garnet_hosttest_shim],
  c_args: garnet_host_test_c_args,
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
  dependencies: [dep_threads],
)
test('dcn41-ddc-ci', dcn41_ddc_ci_test, suite: ['host', 'v030', 'dcn'])

native_ptmem_inc = custom_target(
  'garnet-native-ptmem-actual-inc',
  input: files(
    '../../src/garnet/tests/test-native-ptmem-production.py',
    '../../src/garnet/src/amd/garnet_submit_internal.hpp',
  ),
  output: 'native_ptmem_actual.inc',
  command: [py3, '@INPUT0@', '@OUTPUT@', '@INPUT1@'],
)

gpuvm_shadow_test = executable(
  'garnet-gpuvm-shadow-test',
  [files('../../src/garnet/tests/gpuvm_shadow_test.cpp'), native_ptmem_inc],
  include_directories: [inc_garnet_src, inc_garnet_amd, inc_garnet_hosttest_shim],
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
)
test('gpuvm-shadow', gpuvm_shadow_test, suite: ['host', 'v030', 'vm'])

pcie_linkloss_test = executable(
  'garnet-pcie-linkloss-test',
  files('../../src/garnet/tests/pcie_linkloss_test.cpp'),
  include_directories: [inc_garnet_src, inc_garnet_amd, inc_garnet_hosttest_shim],
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
)
test('pcie-linkloss', pcie_linkloss_test, suite: ['host', 'v030', 'pcie'])

# ---------------------------------------------------------------------------
# 12. src/garnet-vt & src/garnet-va-gva (Linux/macOS Vulkan Video host suites)
# ---------------------------------------------------------------------------
if has_vk_video_headers
  vt_platform_deps = garnet_host_system == 'darwin' ? [dependency('appleframeworks', modules: ['IOKit', 'CoreFoundation'])] : []
  vt_host_c_args = garnet_host_test_c_args + garnet_vk_c_args + ['-D_GNU_SOURCE']

  vt_core_lib = static_library(
    'garnet_vt_host_test',
    files(
      '../../src/garnet-vt/garnet_vt_import.c',
      '../../src/garnet-vt/garnet_vt_device.c',
      '../../src/garnet-vt/garnet_vt_session.c',
      '../../src/garnet-vt/garnet_vt_pipeline.c',
      '../../src/garnet-vt/garnet_vt_engine.c',
      '../../src/garnet-vt/garnet_vt_nal.c',
      '../../src/garnet-vt/garnet_vt_h264.c',
      '../../src/garnet-vt/garnet_vt_h265.c',
      '../../src/garnet-vt/garnet_vt_h264_encode.c',
      '../../src/garnet-vt/garnet_vt_h265_encode.c',
      '../../src/garnet-vt/garnet_vt_av1_encode.c',
      '../../src/garnet-vt/garnet_vt_reorder.c',
      '../../src/garnet-vt/garnet_vt_vp9.c',
      '../../src/garnet-vt/garnet_vt_images.c',
      '../../src/garnet-vt/garnet_vt_av1.c',
      '../../src/garnet-vt/garnet_vt_av1_decode.c',
      '../../src/garnet-vt/garnet_vt_jpeg.c',
    ),
    include_directories: [inc_garnet_vt, inc_garnet_metal, inc_garnet_src],
    c_args: vt_host_c_args,
  )

  vt_codecs_test = executable(
    'garnet-vt-codecs-test',
    files('../../src/garnet-vt/tests/test-vt-codecs.c'),
    include_directories: [inc_garnet_vt, inc_garnet_metal, inc_garnet_src],
    c_args: vt_host_c_args,
    link_args: garnet_host_test_link_args,
    link_with: [vt_core_lib],
    dependencies: [dep_m, dep_dl, dep_threads] + vt_platform_deps,
  )
  test('vt-codecs', vt_codecs_test, suite: ['host', 'vt'])

  vt_hardening_test = executable(
    'garnet-vt-hardening-test',
    files('../../src/garnet-vt/tests/test-vt-hardening.c'),
    include_directories: [inc_garnet_vt, inc_garnet_metal, inc_garnet_src],
    c_args: vt_host_c_args,
    link_args: garnet_host_test_link_args,
    link_with: [vt_core_lib],
    dependencies: [dep_m, dep_dl, dep_threads] + vt_platform_deps,
  )
  test('vt-hardening', vt_hardening_test, suite: ['host', 'vt'])

  va_gva_test = executable(
    'garnet-va-gva-test',
    files(
      '../../src/garnet-va-gva/tests/test-va-gva.c',
      '../../src/garnet-va-gva/garnet_va_gva_parameters.c',
      '../../src/garnet-va-gva/garnet_va_gva_bridge.c',
      '../../src/garnet-vt/garnet_vt_h264.c',
      '../../src/garnet-vt/garnet_vt_h265.c',
      '../../src/garnet-vt/garnet_vt_av1.c',
      '../../src/garnet-vt/garnet_vt_av1_decode.c',
      '../../src/garnet-vt/garnet_vt_session.c',
      '../../src/garnet-vt/garnet_vt_images.c',
      '../../src/garnet-vt/garnet_vt_import.c',
    ),
    include_directories: [
      inc_garnet_va_gva,
      inc_garnet_media_ext,
      inc_garnet_metal,
      inc_garnet_vt,
      inc_garnet_src,
    ],
    c_args: vt_host_c_args,
    link_args: garnet_host_test_link_args,
    dependencies: [dep_m, dep_threads] + vt_platform_deps,
  )
  test('va-gva', va_gva_test, suite: ['host', 'va-gva'])
endif

# ---------------------------------------------------------------------------
# 13. src/garnet-metal/pm4 (GFX12 PM4 fast-path builders)
# ---------------------------------------------------------------------------
pm4_host_c_args = garnet_host_test_c_args + ['-D_GNU_SOURCE', '-D_DARWIN_C_SOURCE']

pm4_core_lib = static_library(
  'garnet_metal_pm4_test',
  files(
    '../../src/garnet-metal/pm4/gm_pm4_shader_cache.c',
    '../../src/garnet-metal/pm4/gm_pm4_compute.c',
    '../../src/garnet-metal/pm4/gm_pm4_ws2d.c',
    '../../src/garnet-metal/pm4/gm_pm4_blit.c',
    '../../src/garnet-metal/pm4/gm_pm4_gfx3d.c',
  ),
  include_directories: [inc_garnet_metal, inc_garnet_src],
  c_args: pm4_host_c_args,
)

pm4_blit_test = executable(
  'garnet-pm4-blit-test',
  files('../../src/garnet-metal/tests/test_pm4_blit.c'),
  include_directories: [inc_garnet_metal, inc_garnet_src],
  c_args: pm4_host_c_args,
  link_args: garnet_host_test_link_args,
  link_with: [pm4_core_lib],
  dependencies: [dep_m, dep_dl, dep_threads],
)
test('pm4-blit', pm4_blit_test, suite: ['host', 'metal', 'pm4'])

pm4_gfx3d_test = executable(
  'garnet-pm4-gfx3d-test',
  files('../../src/garnet-metal/tests/test_pm4_gfx3d.c'),
  include_directories: [inc_garnet_metal, inc_garnet_src],
  c_args: pm4_host_c_args,
  link_args: garnet_host_test_link_args,
  link_with: [pm4_core_lib],
  dependencies: [dep_m, dep_dl, dep_threads],
)
test('pm4-gfx3d', pm4_gfx3d_test, suite: ['host', 'metal', 'pm4'])

if has_vulkan_headers
  issue21_metal_core_test = executable(
    'test-core-issue21-metal',
    files(
      '../../src/garnet-metal/tests/test-core-issue21-metal.c',
      '../../src/garnet-metal/tests/mock_vk_device.c',
      '../../src/garnet-metal/core/gm_gate_policy.c',
      '../../src/garnet-metal/core/gm_memory_pool.c',
      '../../src/garnet-metal/core/gm_surface_display.c',
      '../../src/garnet-metal/core/gm_texture_format.c',
      '../../src/garnet-metal/core/gm_vk_device.c',
    ),
    include_directories: [inc_garnet_metal, inc_garnet_src],
    c_args: pm4_host_c_args + garnet_vk_c_args,
    link_args: garnet_host_test_link_args,
    dependencies: [dep_m, dep_dl, dep_threads],
  )
  test('test-core-issue21-metal', issue21_metal_core_test, suite: ['host', 'metal', 'v030'])
endif
