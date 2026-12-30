/*
 * test-m2vrt-cutover.c - Linux/macOS Clang ASan+UBSan behavioral & contract suite
 * for the v0.3.0 garnet-m2vrt runtime cutover:
 *   - garnet_m2vrt.h C11 ABI struct sizes & constants
 *   - garnet_m2vrt_loader.h fail-closed dynamic loader & error formatting
 *   - gm2vrt_plan_compute_threads partial-TG / grid-tile lowering (retiring 8-region decomposition)
 *   - garnet_m2vrt_bind.h Set-1 bindless slot allocator, ArgumentTable bump allocator,
 *     bind-plan & runtime-facts parsing, variant JSON & cache digest
 *   - Source-contract pins verifying retirement of garnet_xlate_v4*.h, garnet_xlate_v5.h,
 *     and gm_decompose_compute_grid, plus live RDNA4R.m2vrt / MTL4Compiler GPL wiring.
 */
#include "garnet_m2vrt.h"
#include "garnet_m2vrt_loader.h"
#include "garnet_m2vrt_bind.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char *read_text_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)n + 1u);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1u, (size_t)n, f);
    buf[got] = '\0';
    fclose(f);
    return buf;
}

static void test_m2vrt_abi_and_loader_fail_closed(void) {
    assert(GM2VRT_ABI_VERSION == 2u);
    assert(GM2VRT_GRBA_VERSION == 2u);
    assert(GM2VRT_MAX_TENSOR_RANK == 16u);
    assert(GM2VRT_MAX_DRM_PLANES == 4u);
    assert(sizeof(gm2vrt_error_info_t) == 16u + GM2VRT_MAX_ERROR_MSG);
    assert(sizeof(gm2vrt_sbt_region_t) == 24u);
    assert(sizeof(gm2vrt_sbt_layout_t) == 104u);
    assert(sizeof(gm2vrt_as_sizes_t) == 24u);
    assert(sizeof(gm2vrt_compute_dispatch_plan_t) == 40u);

    gm2vrt_api_t api;
    char err[256] = { 0 };
    assert(gm2vrt_api_load(NULL, "/nonexistent/libgarnet_m2vrt.so", err, sizeof(err)) != 0);
    assert(gm2vrt_api_load(&api, NULL, err, sizeof(err)) != 0);
    assert(gm2vrt_api_load(&api, "", err, sizeof(err)) != 0);
    assert(gm2vrt_api_load(&api, "/nonexistent/libgarnet_m2vrt.so", err, sizeof(err)) != 0);
    assert(!api.loaded && api.dl == NULL);
    assert(err[0] != '\0');

    char msg[256] = { 0 };
    gm2vrt_format_last_error(&api, msg, sizeof(msg));
    assert(strstr(msg, "not loaded") != NULL);

    gm2vrt_runtime_handle_t rt;
    memset(&rt, 0, sizeof(rt));
    assert(gm2vrt_runtime_open_device(&rt, "/nonexistent/libgarnet_m2vrt.so", NULL, err, sizeof(err)) != 0);
    assert(!rt.active);
    gm2vrt_runtime_close(&rt);
}

static void test_compute_partial_tg_and_grid_tile_planning(void) {
    gm2vrt_compute_dispatch_plan_t plan;

    /* 1. Uniform grid (no ragged edge). */
    const uint32_t uniform_grid[3] = { 64u, 32u, 2u };
    const uint32_t tg[3] = { 16u, 16u, 1u };
    assert(gm2vrt_plan_compute_threads(NULL, uniform_grid, tg, 1u, &plan) == GM2VRT_OK);
    assert(plan.is_ragged == 0u);
    assert(plan.uses_grid_tile == 0u);
    assert(plan.workgroup_size[0] == 16u && plan.workgroup_size[1] == 16u && plan.workgroup_size[2] == 1u);
    assert(plan.group_count[0] == 4u && plan.group_count[1] == 2u && plan.group_count[2] == 2u);

    /* 2. Ragged 3D grid, partition-oblivious -> 256x1x1 workgroups over 8x8x4 grid_tile in 1 dispatch. */
    const uint32_t ragged_3d[3] = { 100u, 50u, 5u };
    assert(gm2vrt_plan_compute_threads(NULL, ragged_3d, tg, 0u, &plan) == GM2VRT_OK);
    assert(plan.is_ragged == 1u);
    assert(plan.uses_grid_tile == 1u);
    assert(plan.workgroup_size[0] == 256u && plan.workgroup_size[1] == 1u && plan.workgroup_size[2] == 1u);
    assert(plan.grid_tile[0] == 8u && plan.grid_tile[1] == 8u && plan.grid_tile[2] == 4u);
    assert(plan.group_count[0] * plan.grid_tile[0] >= ragged_3d[0]);
    assert(plan.group_count[1] * plan.grid_tile[1] >= ragged_3d[1]);
    assert(plan.group_count[2] * plan.grid_tile[2] >= ragged_3d[2]);

    /* 3. Ragged 2D grid, partition-observing -> single partial-TG dispatch at exact tg size. */
    const uint32_t ragged_2d[3] = { 100u, 50u, 1u };
    assert(gm2vrt_plan_compute_threads(NULL, ragged_2d, tg, 1u, &plan) == GM2VRT_OK);
    assert(plan.is_ragged == 1u);
    assert(plan.uses_grid_tile == 0u);
    assert(plan.workgroup_size[0] == 16u && plan.workgroup_size[1] == 16u && plan.workgroup_size[2] == 1u);
    assert(plan.group_count[0] == 7u && plan.group_count[1] == 4u && plan.group_count[2] == 1u);

    /* 4. Zero grid dimension -> zero groups cleanly; zero tg dimension -> fail closed. */
    const uint32_t zero_grid[3] = { 0u, 16u, 1u };
    assert(gm2vrt_plan_compute_threads(NULL, zero_grid, tg, 1u, &plan) == GM2VRT_OK);
    assert(plan.group_count[0] == 0u && plan.group_count[1] == 0u && plan.group_count[2] == 0u);

    const uint32_t bad_tg[3] = { 16u, 0u, 1u };
    assert(gm2vrt_plan_compute_threads(NULL, ragged_2d, bad_tg, 1u, &plan) == GM2VRT_ERR_INVALID_ARG);
}

static void test_unified_bind_helpers_and_runtime_facts(void) {
    /* Set-1 bindless slot allocator roundtrip. */
    gm2vrt_slot_alloc_t alloc;
    assert(rdna4x_v4_slot_alloc_init(&alloc, 8u) == 0);
    uint32_t s1 = rdna4x_v4_slot_alloc_take(&alloc);
    uint32_t s2 = rdna4x_v4_slot_alloc_take(&alloc);
    assert(s1 >= 1u && s2 >= 1u && s1 != s2);
    rdna4x_v4_slot_alloc_give(&alloc, s1);
    uint32_t s3 = rdna4x_v4_slot_alloc_take(&alloc);
    assert(s3 == s1);
    rdna4x_v4_slot_alloc_destroy(&alloc);

    /* 16-byte aligned ArgumentTable bump allocator. */
    size_t used = 0u, off = 0u;
    uint64_t gpu = 0ull;
    assert(rdna4x_v4_arg_bump_alloc(&used, 256u, 24u, 16u, 0x10000ull, &off, &gpu) == 1);
    assert(off == 0u && gpu == 0x10000ull && used == 24u);
    assert(rdna4x_v4_arg_bump_alloc(&used, 256u, 32u, 16u, 0x10000ull, &off, &gpu) == 1);
    assert(off == 32u && gpu == 0x10020ull && used == 64u);
    assert(rdna4x_v4_arg_bump_alloc(&used, 256u, 512u, 16u, 0x10000ull, &off, &gpu) == 0);

    /* RuntimeFacts + deterministic VariantKey JSON digest. */
    const char *meta =
        "{\"v5_runtime_facts\":{\"mask\":3,\"color_write_mask\":1,"
        "\"slots\":[{\"fact\":0,\"stage\":2,\"class\":1,\"index\":0,\"flags\":0}]}}";
    gm2vrt_runtime_facts_t facts;
    assert(rdna4x_v5_runtime_facts_parse(meta, strlen(meta), &facts) == 0);
    assert((facts.mask & 3ull) == 3ull);
    assert(facts.nslots == 1u);

    gm2vrt_variant_json_t j;
    rdna4x_v5_vj_begin(&j);
    rdna4x_v5_vj_bool(&j, "partial_threadgroups", 1);
    assert(rdna4x_v5_vj_end(&j) == 0);
    char sha1[65], sha2[65];
    rdna4x_v5_pipeline_cache_sha(sha1, "m2vrt-base", j.buf, j.len);
    rdna4x_v5_pipeline_cache_sha(sha2, "m2vrt-base", j.buf, j.len);
    assert(strcmp(sha1, sha2) == 0 && strlen(sha1) == 64u);

    /* Empty vertex descriptor (vertex-pulling shader after omitting valid orphan layouts)
     * validates cleanly, while out-of-range layout indices fail closed. */
    rdna4x_v4_vertex_descriptor_t empty_vd;
    memset(&empty_vd, 0, sizeof(empty_vd));
    empty_vd.struct_size = (uint32_t)sizeof(empty_vd);
    assert(rdna4x_v4_vertex_descriptor_validate(&empty_vd, 0) == 0);
    rdna4x_v4_vertex_buffer_layout_t bad_lay = {
        .buffer_index = RDNA4X_V4_MAX_VERTEX_LAYOUTS,
        .stride = 16u,
        .step_function = 1u,
        .step_rate = 1u,
    };
    empty_vd.layout_count = 1u;
    empty_vd.layouts = &bad_lay;
    assert(rdna4x_v4_vertex_descriptor_validate(&empty_vd, 0) != 0);
}

static void test_big_bang_retirement_source_pins(void) {
    /* 1. Retired compatibility/xlate headers must be physically absent. */
    assert(access("src/garnet-metal/garnet_xlate_v4.h", F_OK) != 0);
    assert(access("src/garnet-metal/garnet_xlate_v4_bind.h", F_OK) != 0);
    assert(access("src/garnet-metal/garnet_xlate_v5.h", F_OK) != 0);
    assert(access("src/garnet-metal/garnet_xlate.h", F_OK) != 0);
    assert(access("src/garnet-metal/garnet_hotswap.h", F_OK) != 0);
    assert(access("src/garnet-metal/core/gm_shader_xlate.h", F_OK) != 0);
    assert(access("src/garnet-metal/core/gm_shader_xlate.c", F_OK) != 0);
    assert(access("src/garnet-metal/garnet_xlate_inflight.h", F_OK) != 0);
    assert(access("src/garnet-metal/garnet_xlate_pool.h", F_OK) != 0);
    assert(access("src/garnet-metal/garnet_m2vrt.h", F_OK) == 0);
    assert(access("src/garnet-metal/garnet_m2vrt_loader.h", F_OK) == 0);
    assert(access("src/garnet-metal/garnet_m2vrt_bind.h", F_OK) == 0);
    assert(access("src/garnet-metal/core/gm_shader_cache.h", F_OK) == 0);
    assert(access("src/garnet-metal/core/gm_shader_cache.c", F_OK) == 0);
    assert(access("src/garnet-metal/garnet_shader_inflight.h", F_OK) == 0);
    assert(access("src/garnet-metal/garnet_shader_pool.h", F_OK) == 0);

    /* 1b. Pure gm2vrt_* ABI v2 binding in garnet_m2vrt_bind.h (zero retired symbols). */
    const char *retired_sym_prefix = "garnet" "x_";
    const char *retired_lib_name = "libgarnet" "xlate";
    char *bind_hdr = read_text_file("src/garnet-metal/garnet_m2vrt_bind.h");
    assert(bind_hdr != NULL);
    assert(strstr(bind_hdr, retired_sym_prefix) == NULL);
    assert(strstr(bind_hdr, retired_lib_name) == NULL);
    static const char *const kRequiredMigratedSyms[] = {
        "\"gm2vrt_abi_version\"",
        "\"gm2vrt_bytes_free\"",
        "\"gm2vrt_shader_profile_fingerprint\"",
        "\"gm2vrt_shader_inspect_air\"",
        "\"gm2vrt_air_module_create\"",
        "\"gm2vrt_air_module_destroy\"",
        "\"gm2vrt_shader_translate_stage\"",
        "\"gm2vrt_shader_translate_stage_modules\"",
        "\"gm2vrt_shader_translate_matmul2d\"",
        "\"gm2vrt_shader_translate_render\"",
        "\"gm2vrt_shader_translate_render_linked\"",
        "\"gm2vrt_shader_translate_render_modules\"",
        "\"gm2vrt_shader_specialize_spirv\"",
        "\"gm2vrt_desc_texture_word\"",
        "\"gm2vrt_desc_bicubic_texels\"",
        "\"gm2vrt_desc_int_channels\"",
        "\"gm2vrt_desc_sampler_word\"",
        "\"gm2vrt_rt_pipeline_profile\"",
        "\"gm2vrt_rt_lower_raygen\"",
        "\"gm2vrt_rt_lower_stage\"",
        "\"gm2vrt_pipeline_profile_fingerprint\"",
        "\"gm2vrt_pipeline_variant_digest\"",
        "\"gm2vrt_pipeline_compile_compute\"",
        "\"gm2vrt_pipeline_compile_tile\"",
        "\"gm2vrt_pipeline_compile_render\"",
        "\"gm2vrt_pipeline_compile_mesh\"",
    };
    for (size_t i = 0u; i < sizeof(kRequiredMigratedSyms) / sizeof(kRequiredMigratedSyms[0]); ++i) {
        assert(strstr(bind_hdr, kRequiredMigratedSyms[i]) != NULL);
    }
    free(bind_hdr);

    char *loader_hdr = read_text_file("src/garnet-metal/garnet_m2vrt_loader.h");
    assert(loader_hdr != NULL);
    assert(strstr(loader_hdr, retired_sym_prefix) == NULL);
    assert(strstr(loader_hdr, retired_lib_name) == NULL);
    free(loader_hdr);

    /* 2. gm_decompose_compute_grid must be retired from garnet_compute_blit_encoder.m. */
    char *enc = read_text_file("src/garnet-metal/garnet_compute_blit_encoder.m");
    assert(enc != NULL);
    assert(strstr(enc, "gm_decompose_compute_grid") == NULL);
    assert(strstr(enc, "gm2vrt_plan_compute_threads") != NULL);
    free(enc);

    /* 3. garnet_metal_internal.h & garnet_backend.m wire gm2vrt_runtime_handle_t. */
    char *hdr = read_text_file("src/garnet-metal/garnet_metal_internal.h");
    assert(hdr != NULL);
    assert(strstr(hdr, "garnet_xlate_v4.h") == NULL);
    assert(strstr(hdr, "garnet_xlate_v5.h") == NULL);
    assert(strstr(hdr, "garnet_xlate.h") == NULL);
    assert(strstr(hdr, "#include \"core/gm_shader_cache.h\"") != NULL);
    assert(strstr(hdr, "#include \"garnet_m2vrt.h\"") != NULL);
    assert(strstr(hdr, "#include \"garnet_m2vrt_loader.h\"") != NULL);
    assert(strstr(hdr, "gm2vrt_runtime_handle_t m2vrt;") != NULL);
    free(hdr);

    char *be = read_text_file("src/garnet-metal/garnet_backend.m");
    assert(be != NULL);
    assert(strstr(be, "gm2vrt_runtime_open_device") != NULL);
    assert(strstr(be, "gm2vrt_runtime_close") != NULL);
    free(be);

    /* 4. garnet_mtl4_compiler.m wires GPL specialization check through RDNA4R.m2vrt. */
    char *m4c = read_text_file("src/garnet-metal/garnet_mtl4_compiler.m");
    assert(m4c != NULL);
    assert(strstr(m4c, "mtl4_compiler_supports_gpl") != NULL);
    free(m4c);

    /* 5. build.sh stages libgarnet_m2vrt.dylib via m2vrt-guard.sh and gm_shader_cache.c. */
    char *bsh = read_text_file("src/garnet-metal/build.sh");
    assert(bsh != NULL);
    assert(strstr(bsh, "libgarnet_m2vrt.dylib") != NULL);
    assert(strstr(bsh, "m2vrt-guard.sh") != NULL);
    assert(strstr(bsh, "core/gm_shader_cache.c") != NULL);
    assert(strstr(bsh, retired_lib_name) == NULL);
    free(bsh);
}

static void test_optional_live_dlopen_roundtrip(void) {
    const char *lib_path = getenv("GARNET_M2VRT_LIB");
    if (!lib_path || !lib_path[0]) return;

    gm2vrt_api_t api;
    char err[256] = { 0 };
    assert(gm2vrt_api_load(&api, lib_path, err, sizeof(err)) == 0);
    assert(api.loaded && api.abi_version() == GM2VRT_ABI_VERSION);

    /* Live partial-TG compute plan via Rust metal2vulkan::pipeline::grid_tile. */
    const uint32_t grid[3] = { 100u, 50u, 3u };
    const uint32_t tg[3] = { 16u, 16u, 1u };
    gm2vrt_compute_dispatch_plan_t cplan;
    assert(gm2vrt_plan_compute_threads(&api, grid, tg, 0u, &cplan) == GM2VRT_OK);
    assert(cplan.is_ragged == 1u && cplan.uses_grid_tile == 1u);
    assert(cplan.workgroup_size[0] == 256u);

    /* Live GRBA v2 archive roundtrip via dlopen'd libgarnet_m2vrt. */
    gm2vrt_grba_archive_t *ar = api.grba_create();
    assert(ar != NULL);
    uint8_t key[32];
    memset(key, 0x5A, sizeof(key));
    const uint8_t payload[6] = { 'g', 'm', '2', 'v', 'r', 't' };
    assert(api.grba_insert(ar, GM2VRT_GRBA_GPL_PART, key, payload, sizeof(payload)) == GM2VRT_OK);
    uint8_t *wire = NULL;
    size_t wire_len = 0u;
    assert(api.grba_encode(ar, &wire, &wire_len) == GM2VRT_OK);
    assert(wire != NULL && wire_len > 16u && memcmp(wire, "GRBA", 4u) == 0);
    gm2vrt_grba_archive_t *dec = NULL;
    assert(api.grba_decode(wire, wire_len, &dec) == GM2VRT_OK);
    assert(api.grba_entry_count(dec) == 1u);
    api.bytes_free(wire, wire_len);
    api.grba_destroy(dec);
    api.grba_destroy(ar);

    /* Live Metal 4 Suspending/Resuming pass chain lowering. */
    const uint32_t chain[2] = { GM2VRT_PASS_SUSPENDING, GM2VRT_PASS_RESUMING };
    uint32_t vk_flags[2] = { 0u, 0u };
    assert(api.mtl4_lower_pass_chain(chain, 2u, vk_flags) == GM2VRT_OK);
    assert(vk_flags[0] != 0u && vk_flags[1] != 0u);

    /* Live MTLTensor 16D Int4 layout validation. */
    gm2vrt_tensor_desc_t tdesc;
    memset(&tdesc, 0, sizeof(tdesc));
    tdesc.data_type = GM2VRT_TENSOR_INT4;
    tdesc.rank = 16u;
    for (uint32_t i = 0u; i < 16u; ++i) tdesc.extents[i] = 1u;
    tdesc.extents[0] = 8u;
    tdesc.extents[15] = 2u;
    gm2vrt_tensor_layout_t tlay;
    assert(api.tensor_validate_layout(&tdesc, &tlay) == GM2VRT_OK);
    assert(tlay.is_sub_byte == 1u && tlay.byte_size == 8u);

    gm2vrt_api_unload(&api);
    assert(!api.loaded);
}

int main(void) {
    test_m2vrt_abi_and_loader_fail_closed();
    test_compute_partial_tg_and_grid_tile_planning();
    test_unified_bind_helpers_and_runtime_facts();
    test_big_bang_retirement_source_pins();
    test_optional_live_dlopen_roundtrip();
    printf("PASS test-m2vrt-cutover\n");
    return 0;
}
