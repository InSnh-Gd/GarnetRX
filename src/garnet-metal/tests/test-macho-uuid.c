/*
 * test-macho-uuid.c - Offline unit tests for core/gm_macho_uuid.h.
 * Covers thin 64-bit LE/BE, thin 32-bit LE, fat universal (preferring x86_64),
 * fat64 universal, truncated/corrupt load commands, missing/zero LC_UUID,
 * non-Mach-O inputs, and symlinks (O_NOFOLLOW).
 */
#include "core/gm_macho_uuid.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

static void put_be64(uint8_t *p, uint64_t v) {
    put_be32(p, (uint32_t)(v >> 32));
    put_be32(p + 4, (uint32_t)(v & 0xffffffffu));
}

static void write_file(const char *path, const uint8_t *data, size_t len) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    if (len > 0u) assert(fwrite(data, 1, len, f) == len);
    assert(fclose(f) == 0);
}

static size_t build_thin_macho(uint8_t *buf, bool is64, bool big_endian,
                               bool include_uuid, const uint8_t uuid[16],
                               uint32_t bad_cmdsize) {
    void (*p32)(uint8_t *, uint32_t) = big_endian ? put_be32 : put_le32;
    uint32_t hdr_sz = is64 ? 32u : 28u;
    uint32_t dummy_sz = 16u;
    uint32_t uuid_sz = include_uuid ? 24u : 0u;
    uint32_t sizeofcmds = dummy_sz + uuid_sz;
    uint32_t ncmds = include_uuid ? 2u : 1u;

    memset(buf, 0, hdr_sz + sizeofcmds);
    uint32_t magic = is64 ? GM_MACHO_MH_MAGIC_64 : GM_MACHO_MH_MAGIC;
    /* Write magic in native file endianness (MH_MAGIC* for LE, MH_CIGAM* when read on LE from BE). */
    p32(buf, magic);
    p32(buf + 16u, ncmds);
    p32(buf + 20u, sizeofcmds);

    /* First load command: dummy LC_SEGMENT_64 (0x19) skipped before LC_UUID. */
    p32(buf + hdr_sz, 0x19u);
    p32(buf + hdr_sz + 4u, bad_cmdsize ? bad_cmdsize : dummy_sz);

    if (include_uuid) {
        p32(buf + hdr_sz + dummy_sz, GM_MACHO_LC_UUID);
        p32(buf + hdr_sz + dummy_sz + 4u, 24u);
        memcpy(buf + hdr_sz + dummy_sz + 8u, uuid, 16u);
    }
    return hdr_sz + sizeofcmds;
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    char path[512], link_path[512];
    snprintf(path, sizeof(path), "%s/gm_macho_uuid_test_%ld.bin", tmp, (long)getpid());
    snprintf(link_path, sizeof(link_path), "%s/gm_macho_uuid_link_%ld.bin", tmp, (long)getpid());

    const uint8_t u_x64[16] = {0x61,0x85,0x1d,0x1f,0x59,0x03,0x36,0x3b,0xa5,0xfc,0x25,0x76,0x7f,0x6e,0x4c,0x23};
    const uint8_t u_arm[16] = {0xaa,0xbb,0xcc,0xdd,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0x00,0xee,0xff};
    const uint8_t u_zero[16] = {0};
    uint8_t got[16];
    uint8_t buf[512];

    /* 1. Thin 64-bit LE */
    size_t n = build_thin_macho(buf, true, false, true, u_x64, 0u);
    write_file(path, buf, n);
    assert(gm_macho_read_uuid_file(path, got) == 0);
    assert(memcmp(got, u_x64, 16u) == 0);

    /* 2. Thin 64-bit BE (MH_CIGAM_64) */
    n = build_thin_macho(buf, true, true, true, u_x64, 0u);
    write_file(path, buf, n);
    assert(gm_macho_read_uuid_file(path, got) == 0);
    assert(memcmp(got, u_x64, 16u) == 0);

    /* 3. Thin 32-bit LE */
    n = build_thin_macho(buf, false, false, true, u_arm, 0u);
    write_file(path, buf, n);
    assert(gm_macho_read_uuid_file(path, got) == 0);
    assert(memcmp(got, u_arm, 16u) == 0);

    /* 4. Fat universal (arm64 first, x86_64 second) -> must select x86_64 */
    memset(buf, 0, sizeof(buf));
    uint8_t slice_arm[128], slice_x64[128];
    size_t sa = build_thin_macho(slice_arm, true, false, true, u_arm, 0u);
    size_t sx = build_thin_macho(slice_x64, true, false, true, u_x64, 0u);
    put_be32(buf, GM_MACHO_FAT_MAGIC);
    put_be32(buf + 4u, 2u);
    put_be32(buf + 8u, 0x0100000cu); /* arm64 */
    put_be32(buf + 16u, 64u);
    put_be32(buf + 20u, (uint32_t)sa);
    put_be32(buf + 28u, GM_MACHO_CPU_TYPE_X86_64);
    put_be32(buf + 36u, 256u);
    put_be32(buf + 40u, (uint32_t)sx);
    memcpy(buf + 64u, slice_arm, sa);
    memcpy(buf + 256u, slice_x64, sx);
    write_file(path, buf, 256u + sx);
    assert(gm_macho_read_uuid_file(path, got) == 0);
    assert(memcmp(got, u_x64, 16u) == 0);

    /* 5. Fat64 universal */
    memset(buf, 0, sizeof(buf));
    put_be32(buf, GM_MACHO_FAT_MAGIC_64);
    put_be32(buf + 4u, 1u);
    put_be32(buf + 8u, GM_MACHO_CPU_TYPE_X86_64);
    put_be64(buf + 16u, 128ull);
    put_be64(buf + 24u, (uint64_t)sx);
    memcpy(buf + 128u, slice_x64, sx);
    write_file(path, buf, 128u + sx);
    assert(gm_macho_read_uuid_file(path, got) == 0);
    assert(memcmp(got, u_x64, 16u) == 0);

    /* 6. Fail-closed cases: symlink, missing LC_UUID, all-zero UUID, corrupt cmdsize, truncated, ELF */
    unlink(link_path);
    assert(symlink(path, link_path) == 0);
    assert(gm_macho_read_uuid_file(link_path, got) != 0);
    assert(memcmp(got, u_zero, 16u) == 0);
    unlink(link_path);

    n = build_thin_macho(buf, true, false, false, u_x64, 0u);
    write_file(path, buf, n);
    assert(gm_macho_read_uuid_file(path, got) != 0);

    n = build_thin_macho(buf, true, false, true, u_zero, 0u);
    write_file(path, buf, n);
    assert(gm_macho_read_uuid_file(path, got) != 0);

    n = build_thin_macho(buf, true, false, true, u_x64, 1024u);
    write_file(path, buf, n);
    assert(gm_macho_read_uuid_file(path, got) != 0);

    n = build_thin_macho(buf, true, false, true, u_x64, 0u);
    write_file(path, buf, 16u);
    assert(gm_macho_read_uuid_file(path, got) != 0);

    const uint8_t elf_hdr[32] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0};
    write_file(path, elf_hdr, sizeof(elf_hdr));
    assert(gm_macho_read_uuid_file(path, got) != 0);

    unlink(path);

    /* 7. gm_macho_pread_exact overflow bounds fail closed with -EINVAL */
    uint8_t scratch[4];
    assert(gm_macho_pread_exact(-1, scratch, sizeof(scratch),
                                (uint64_t)INT64_MAX + 1u) == -EINVAL);
    assert(gm_macho_pread_exact(-1, scratch, sizeof(scratch),
                                (uint64_t)INT64_MAX) == -EINVAL);
    assert(gm_macho_pread_exact(-1, scratch, sizeof(scratch),
                                (uint64_t)INT64_MAX - 1u) == -EINVAL);

    /* 8. Optional real binary check when invoked with a shipped Mach-O path */
    const char *real_bin = getenv("GM_TEST_MACHO_PATH");
    if (real_bin && real_bin[0]) {
        assert(gm_macho_read_uuid_file(real_bin, got) == 0);
        assert(gm_macho_uuid_nonzero(got));
    }

    printf("PASS test-macho-uuid\n");
    return 0;
}
