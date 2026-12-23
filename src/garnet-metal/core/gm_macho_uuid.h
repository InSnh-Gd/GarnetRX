/*
 * gm_macho_uuid.h - Bounded pure-C Mach-O LC_UUID reader (thin 32/64 & fat universal).
 *
 * Reads only the Mach-O header and load-command region via pread() (capped at
 * 1 MiB) so callers never mmap or hash multi-megabyte dylibs just to derive a
 * cache identity. Fails closed (returns -1) on symlinks, non-regular files,
 * truncated headers, corrupt cmdsize values, missing LC_UUID, or all-zero UUID.
 */
#ifndef GARNET_METAL_CORE_GM_MACHO_UUID_H
#define GARNET_METAL_CORE_GM_MACHO_UUID_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GM_MACHO_MH_MAGIC       0xfeedfaceu
#define GM_MACHO_MH_CIGAM       0xcefaedfeu
#define GM_MACHO_MH_MAGIC_64    0xfeedfacfu
#define GM_MACHO_MH_CIGAM_64    0xcffaedfeu
#define GM_MACHO_FAT_MAGIC      0xcafebabeu
#define GM_MACHO_FAT_CIGAM      0xbebafecau
#define GM_MACHO_FAT_MAGIC_64   0xcafebabfu
#define GM_MACHO_FAT_CIGAM_64   0xbfbafecau
#define GM_MACHO_LC_UUID        0x1bu
#define GM_MACHO_CPU_TYPE_X86_64 0x01000007u

#define GM_MACHO_MAX_CMDS_BYTES (1u << 20) /* 1 MiB load-commands cap */
#define GM_MACHO_MAX_FAT_ARCHES 32u

static inline uint32_t gm_macho_bswap32(uint32_t v) {
    return ((v & 0x000000ffu) << 24) |
           ((v & 0x0000ff00u) << 8)  |
           ((v & 0x00ff0000u) >> 8)  |
           ((v & 0xff000000u) >> 24);
}

static inline uint64_t gm_macho_bswap64(uint64_t v) {
    return ((uint64_t)gm_macho_bswap32((uint32_t)(v & 0xffffffffu)) << 32) |
           (uint64_t)gm_macho_bswap32((uint32_t)(v >> 32));
}

static inline uint32_t gm_macho_read_u32(const uint8_t *p, bool swap) {
    uint32_t v = 0u;
    memcpy(&v, p, sizeof(v));
    return swap ? gm_macho_bswap32(v) : v;
}

static inline uint32_t gm_macho_read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static inline uint64_t gm_macho_read_be64(const uint8_t *p) {
    return ((uint64_t)gm_macho_read_be32(p) << 32) |
           (uint64_t)gm_macho_read_be32(p + 4);
}

static inline int gm_macho_pread_exact(int fd, void *buf, size_t len, uint64_t off) {
    if (off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off) return -EINVAL;
    uint8_t *dst = (uint8_t *)buf;
    size_t got = 0u;
    while (got < len) {
        ssize_t n = pread(fd, dst + got, len - got, (off_t)(off + got));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) return -EIO;
        got += (size_t)n;
    }
    return 0;
}

static inline bool gm_macho_uuid_nonzero(const uint8_t uuid[16]) {
    uint8_t acc = 0u;
    for (size_t i = 0u; i < 16u; ++i) acc |= uuid[i];
    return acc != 0u;
}

static inline int gm_macho_parse_slice_fd(int fd, uint64_t file_size,
                                          uint64_t slice_off, uint64_t slice_size,
                                          uint8_t uuid_out[16]) {
    if (slice_off > file_size || slice_size > file_size - slice_off) return -EINVAL;
    if (slice_size < 28u) return -EINVAL;

    uint8_t hdr[32];
    memset(hdr, 0, sizeof(hdr));
    if (gm_macho_pread_exact(fd, hdr, 28u, slice_off) != 0) return -EIO;

    uint32_t magic_raw = 0u;
    memcpy(&magic_raw, hdr, sizeof(magic_raw));
    bool swap = false;
    uint32_t hdr_size = 0u;
    if (magic_raw == GM_MACHO_MH_MAGIC_64) {
        swap = false;
        hdr_size = 32u;
    } else if (magic_raw == GM_MACHO_MH_CIGAM_64) {
        swap = true;
        hdr_size = 32u;
    } else if (magic_raw == GM_MACHO_MH_MAGIC) {
        swap = false;
        hdr_size = 28u;
    } else if (magic_raw == GM_MACHO_MH_CIGAM) {
        swap = true;
        hdr_size = 28u;
    } else {
        return -EINVAL;
    }

    if (hdr_size > slice_size) return -EINVAL;
    if (hdr_size == 32u && gm_macho_pread_exact(fd, hdr + 28u, 4u, slice_off + 28u) != 0)
        return -EIO;

    uint32_t ncmds = gm_macho_read_u32(hdr + 16u, swap);
    uint32_t sizeofcmds = gm_macho_read_u32(hdr + 20u, swap);
    if (ncmds == 0u || sizeofcmds < 8u || sizeofcmds > GM_MACHO_MAX_CMDS_BYTES)
        return -EINVAL;
    if (sizeofcmds > slice_size - hdr_size)
        return -EINVAL;

    uint8_t *cmds = (uint8_t *)malloc(sizeofcmds);
    if (!cmds) return -ENOMEM;
    if (gm_macho_pread_exact(fd, cmds, sizeofcmds, slice_off + hdr_size) != 0) {
        free(cmds);
        return -EIO;
    }

    int rc = -ENOENT;
    uint32_t pos = 0u;
    for (uint32_t i = 0u; i < ncmds; ++i) {
        if (pos > sizeofcmds || sizeofcmds - pos < 8u) {
            rc = -EINVAL;
            break;
        }
        uint32_t cmd = gm_macho_read_u32(cmds + pos, swap);
        uint32_t cmdsize = gm_macho_read_u32(cmds + pos + 4u, swap);
        if (cmdsize < 8u || (cmdsize & 3u) != 0u || cmdsize > sizeofcmds - pos) {
            rc = -EINVAL;
            break;
        }
        if (cmd == GM_MACHO_LC_UUID) {
            if (cmdsize < 24u) {
                rc = -EINVAL;
                break;
            }
            if (!gm_macho_uuid_nonzero(cmds + pos + 8u)) {
                rc = -EINVAL;
                break;
            }
            memcpy(uuid_out, cmds + pos + 8u, 16u);
            rc = 0;
            break;
        }
        pos += cmdsize;
    }

    free(cmds);
    return rc;
}

static inline int gm_macho_read_uuid_file(const char *path, uint8_t uuid_out[16]) {
    if (!uuid_out) return -EINVAL;
    memset(uuid_out, 0, 16u);
    if (!path || !path[0]) return -EINVAL;

    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -errno;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 28) {
        close(fd);
        return -EINVAL;
    }
    uint64_t file_size = (uint64_t)st.st_size;

    uint8_t top[8];
    if (gm_macho_pread_exact(fd, top, sizeof(top), 0u) != 0) {
        close(fd);
        return -EIO;
    }
    uint32_t be_magic = gm_macho_read_be32(top);
    int rc = -EINVAL;

    if (be_magic == GM_MACHO_FAT_MAGIC || be_magic == GM_MACHO_FAT_MAGIC_64) {
        bool fat64 = (be_magic == GM_MACHO_FAT_MAGIC_64);
        uint32_t nfat = gm_macho_read_be32(top + 4u);
        uint64_t entry_sz = fat64 ? 32u : 20u;
        if (nfat > 0u && nfat <= GM_MACHO_MAX_FAT_ARCHES &&
            8u + (uint64_t)nfat * entry_sz <= file_size) {
            uint64_t best_off = 0u, best_sz = 0u;
            bool have_best = false;
            for (uint32_t i = 0u; i < nfat; ++i) {
                uint8_t ent[32];
                if (gm_macho_pread_exact(fd, ent, (size_t)entry_sz, 8u + (uint64_t)i * entry_sz) != 0) {
                    have_best = false;
                    break;
                }
                uint32_t cputype = gm_macho_read_be32(ent);
                uint64_t off = fat64 ? gm_macho_read_be64(ent + 8u) : (uint64_t)gm_macho_read_be32(ent + 8u);
                uint64_t sz  = fat64 ? gm_macho_read_be64(ent + 16u) : (uint64_t)gm_macho_read_be32(ent + 12u);
                if (off > file_size || sz > file_size - off) continue;
                if (cputype == GM_MACHO_CPU_TYPE_X86_64) {
                    best_off = off;
                    best_sz = sz;
                    have_best = true;
                    break;
                }
                if (!have_best) {
                    best_off = off;
                    best_sz = sz;
                    have_best = true;
                }
            }
            if (have_best) {
                rc = gm_macho_parse_slice_fd(fd, file_size, best_off, best_sz, uuid_out);
            }
        }
    } else {
        rc = gm_macho_parse_slice_fd(fd, file_size, 0u, file_size, uuid_out);
    }

    close(fd);
    if (rc != 0) memset(uuid_out, 0, 16u);
    return rc;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_MACHO_UUID_H */
