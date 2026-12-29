#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../dgf_block_pure.h"
#include "../../common/garnet_demo_common.h"

static void test_single_block_1_to_64_tris(void) {
    // Verify round-trip bit-exact vertex coordinates and indices across 1..64 triangle blocks
    // exercising RESTART, EDGE1, EDGE2, and BACKTRACK control codes + user_data.
    for (uint32_t ntris = 1u; ntris <= 64u; ntris += (ntris < 8u ? 1u : 7u)) {
        DGFBlockInput in;
        memset(&in, 0, sizeof(in));
        in.exponent = 120u; // step = 2^-7
        in.geom_id = (uint16_t)(100u + ntris);
        in.prim_base = (uint16_t)(ntris * 3u);
        in.has_user_data = (ntris & 1u) ? 1u : 0u;
        in.user_data = 0xdeadbeefu ^ ntris;

        // Build a triangle strip fan/chain that fits within 64 verts & 128 bytes.
        uint32_t nverts = (ntris + 2u <= 50u) ? (ntris + 2u) : 50u;
        in.num_verts = (uint8_t)nverts;
        for (uint32_t v = 0u; v < nverts; ++v) {
            in.qverts[v][0] = -500 + (int32_t)(v & 7u);
            in.qverts[v][1] = 1200 + (int32_t)((v >> 3) & 7u);
            in.qverts[v][2] = -300 + (int32_t)((v * 3u) & 7u);
        }

        // First triangle RESTART, then alternate EDGE1/EDGE2/BACKTRACK within bounds.
        in.num_tris = (uint8_t)ntris;
        in.ctrl[0] = DGF_STRIP_RESTART;
        in.tris[0][0] = 0u;
        in.tris[0][1] = 1u;
        in.tris[0][2] = 2u;
        uint32_t next_v = 3u;
        for (uint32_t t = 1u; t < ntris; ++t) {
            uint8_t nv = (next_v < nverts) ? (uint8_t)(next_v++) : (uint8_t)(t % nverts);
            if (t >= 2u && (t % 5u) == 0u &&
                in.ctrl[t - 1u] != DGF_STRIP_RESTART && in.ctrl[t - 1u] != DGF_STRIP_BACKTRACK) {
                in.ctrl[t] = DGF_STRIP_BACKTRACK;
                if (in.ctrl[t - 1u] == DGF_STRIP_EDGE1) {
                    in.tris[t][0] = in.tris[t - 2u][0];
                    in.tris[t][1] = in.tris[t - 2u][2];
                } else {
                    in.tris[t][0] = in.tris[t - 2u][2];
                    in.tris[t][1] = in.tris[t - 2u][1];
                }
                in.tris[t][2] = nv;
            } else if ((t & 1u) == 1u) {
                in.ctrl[t] = DGF_STRIP_EDGE1;
                in.tris[t][0] = in.tris[t - 1u][2];
                in.tris[t][1] = in.tris[t - 1u][1];
                in.tris[t][2] = nv;
            } else {
                in.ctrl[t] = DGF_STRIP_EDGE2;
                in.tris[t][0] = in.tris[t - 1u][0];
                in.tris[t][1] = in.tris[t - 1u][2];
                in.tris[t][2] = nv;
            }
        }

        DGFBlock blk;
        DGFBlockBounds bnd;
        assert(sizeof(DGFBlock) == 128u);
        assert(dgf_encode_block(&in, &blk, &bnd));

        DGFDecodedBlock dec;
        assert(dgf_decode_block(&blk, &dec));
        assert(dec.header.magic == DGF_MAGIC);
        assert(dec.header.num_verts == in.num_verts);
        assert(dec.header.num_tris == in.num_tris);
        assert(dec.header.geom_id == in.geom_id);
        assert(dec.header.prim_base == in.prim_base);
        if (in.has_user_data) assert(dec.header.user_data == in.user_data);

        // Compare triangle vertex quantized positions bit-for-bit (vertex IDs are canonicalized).
        for (uint32_t t = 0u; t < ntris; ++t) {
            for (int k = 0; k < 3; ++k) {
                uint8_t iv = in.tris[t][k];
                uint8_t dv = dec.tris[t][k];
                for (int a = 0; a < 3; ++a) {
                    assert(dec.qverts[dv][a] == in.qverts[iv][a]);
                    float exp_f = ldexpf((float)in.qverts[iv][a], (int)in.exponent - 127);
                    assert(dec.verts[dv][a] == exp_f);
                }
            }
        }
    }
    printf("PASS: dgf_single_block_1_to_64_tris (including BACKTRACK + user_data)\n");
}

static void test_watertight_and_compression_ratio(void) {
    DGFMesh mesh;
    assert(dgf_generate_displaced_torus(60000u, &mesh));

    DGFEncodedMesh enc;
    assert(dgf_encode_mesh(&mesh, 0, &enc));
    assert(enc.total_tris == mesh.num_tris);

    double bytes_per_tri = (double)((size_t)enc.num_blocks * DGF_BLOCK_BYTES) / (double)enc.total_tris;
    double raw_bytes = (double)mesh.num_verts * 12.0 + (double)mesh.num_tris * 12.0;
    double ratio = raw_bytes / (double)((size_t)enc.num_blocks * DGF_BLOCK_BYTES);

    printf("INFO: dgf_torus tris=%u blocks=%u avg_tris_per_blk=%.2f B/tri=%.2f ratio=%.2fx\n",
           enc.total_tris, enc.num_blocks,
           (double)enc.total_tris / (double)enc.num_blocks, bytes_per_tri, ratio);
    assert(bytes_per_tri < 3.5);

    // Watertightness check: decode every block and verify every directed edge (A->B)
    // has a matching opposite directed edge (B->A) with bit-identical float3 endpoints!
    // On a closed torus, sum of directed edge hashes (xor of ordered endpoints) must cancel to 0!
    uint64_t edge_xor_x = 0u, edge_xor_y = 0u, edge_xor_z = 0u;
    uint32_t decoded_tris = 0u;
    for (uint32_t b = 0u; b < enc.num_blocks; ++b) {
        DGFDecodedBlock dec;
        assert(dgf_decode_block(&enc.blocks[b], &dec));
        decoded_tris += dec.header.num_tris;
        for (uint32_t t = 0u; t < dec.header.num_tris; ++t) {
            for (int e = 0; e < 3; ++e) {
                uint8_t ia = dec.tris[t][e];
                uint8_t ib = dec.tris[t][(e + 1) % 3];
                uint32_t ax, ay, az, bx, by, bz;
                memcpy(&ax, &dec.verts[ia][0], 4);
                memcpy(&ay, &dec.verts[ia][1], 4);
                memcpy(&az, &dec.verts[ia][2], 4);
                memcpy(&bx, &dec.verts[ib][0], 4);
                memcpy(&by, &dec.verts[ib][1], 4);
                memcpy(&bz, &dec.verts[ib][2], 4);
                // Commutative edge hash: (A,B) and (B,A) produce identical hash so closed manifold cancels to 0.
                uint64_t ha = ((uint64_t)ax * UINT64_C(0x9e3779b1)) ^ ((uint64_t)ay * UINT64_C(0x85ebca77)) ^ ((uint64_t)az * UINT64_C(0xc2b2ae3d));
                uint64_t hb = ((uint64_t)bx * UINT64_C(0x9e3779b1)) ^ ((uint64_t)by * UINT64_C(0x85ebca77)) ^ ((uint64_t)bz * UINT64_C(0xc2b2ae3d));
                edge_xor_x ^= (ha + hb);
                edge_xor_y ^= (ha ^ hb);
                edge_xor_z ^= ((ha | 1u) * (hb | 1u));
            }
        }
    }
    assert(decoded_tris == mesh.num_tris);
    assert(edge_xor_x == 0u && edge_xor_y == 0u && edge_xor_z == 0u);
    printf("PASS: dgf_watertight_closed_manifold_bit_exact (%.2f B/tri < 3.5 B/tri)\n", bytes_per_tri);

    dgf_encoded_free(&enc);
    dgf_mesh_free(&mesh);
}

static void test_obj_loader_and_negative_bounds(void) {
    const char *tmp = getenv("TMPDIR");
    char path[512];
    snprintf(path, sizeof(path), "%s/dgf_test_cube.obj", tmp ? tmp : "/tmp");
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    fprintf(f,
            "# unit cube\n"
            "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\n"
            "v 0 0 1\nv 1 0 1\nv 1 1 1\nv 0 1 1\n"
            "f 1/1/1 2/2/1 3/3/1 4/4/1\n"
            "f 5 6 7 8\n"
            "f -8 -7 -3 -4\n");
    fclose(f);

    DGFMesh m;
    assert(dgf_load_obj(path, &m));
    assert(m.num_verts == 8u);
    assert(m.num_tris == 6u); // 3 quads -> 6 tris

    DGFEncodedMesh enc;
    assert(dgf_encode_mesh(&m, 16, &enc));
    assert(enc.num_blocks == 1u);
    assert(enc.total_tris == 6u);

    // Malformed magic rejected cleanly
    DGFBlock bad = enc.blocks[0];
    bad.words[0] = (bad.words[0] & ~0xfu) | 0x9u;
    DGFDecodedBlock dec;
    assert(!dgf_decode_block(&bad, &dec));

    dgf_encoded_free(&enc);
    dgf_mesh_free(&m);
    remove(path);
    printf("PASS: dgf_obj_loader_and_negative_bounds\n");
}

static void test_vk_loader_candidate_priority(void) {
    char json_path[] = "/tmp/garnet_demo_icd_XXXXXX";
    int fd = mkstemp(json_path);
    assert(fd >= 0);
    const char *manifest = "{\"ICD\":{\"library_path\":\"/opt/garnet/libvulkan_radeon.dylib\"}}\n";
    assert(write(fd, manifest, strlen(manifest)) == (ssize_t)strlen(manifest));
    close(fd);

    char out[GDEMO_VK_MAX_CANDIDATES][GDEMO_VK_PATH_MAX];
    size_t n = gdemo_vk_collect_loader_candidates(
        true, "/custom/libvulkan.1.dylib", json_path, out, GDEMO_VK_MAX_CANDIDATES);
    int idx_env = -1, idx_icd = -1, idx_standalone = -1, idx_bundle = -1, idx_vulkan = -1, idx_usr = -1;
    for (size_t i = 0u; i < n; ++i) {
        if (strcmp(out[i], "/custom/libvulkan.1.dylib") == 0) idx_env = (int)i;
        if (strcmp(out[i], "/opt/garnet/libvulkan_radeon.dylib") == 0) idx_icd = (int)i;
        if (strcmp(out[i], "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib") == 0) idx_standalone = (int)i;
        if (strcmp(out[i], "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib") == 0) idx_bundle = (int)i;
        if (strcmp(out[i], "/Library/Vulkan/lib/libvulkan.1.dylib") == 0) idx_vulkan = (int)i;
        if (strcmp(out[i], "/usr/local/lib/libvulkan.1.dylib") == 0) idx_usr = (int)i;
    }
    assert(idx_env == 0);
    assert(idx_icd > idx_env);
    assert(idx_standalone > idx_icd);
    assert(idx_bundle > idx_standalone);
    assert(idx_vulkan > idx_bundle);
    assert(idx_usr > idx_vulkan);
    remove(json_path);
    printf("PASS: dgf_vk_loader_candidate_priority\n");
}

int main(void) {
    test_single_block_1_to_64_tris();
    test_watertight_and_compression_ratio();
    test_obj_loader_and_negative_bounds();
    test_vk_loader_candidate_priority();
    return 0;
}
