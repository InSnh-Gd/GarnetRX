#ifndef __APPLE__
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#else
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif
#include "garnet_cl_compiler.h"
#include "garnet_cl_probe_pure.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define GARNET_CL_MAX_OPT_TOKENS 64u
#define GARNET_CL_MAX_OPT_LEN 256u
#define GARNET_CL_MAX_SPIRV_BYTES (64u * 1024u * 1024u)

static bool token_has_forbidden_chars(const char *tok) {
    /* The compiler is started without a shell, so an expression is safe as the value of a macro. */
    const char *value = strncmp(tok, "-D", 2u) == 0 ? strchr(tok, '=') : NULL;
    for (const char *c = tok; *c; ++c) {
        const unsigned char *p = (const unsigned char *)c;
        if (*p < 0x21u || *p > 0x7Eu) return true;
        if (value && c > value && (*c == '(' || *c == ')' || *c == '*')) continue;
        switch (*p) {
            case ';':
            case '|':
            case '&':
            case '$':
            case '`':
            case '(':
            case ')':
            case '<':
            case '>':
            case '\\':
            case '\'':
            case '"':
            case '*':
            case '?':
            case '!':
                return true;
            default:
                break;
        }
    }
    return false;
}

static bool token_is_allowed_option(const char *tok) {
    if (!tok || tok[0] != '-' || tok[1] == '\0') return false;
    if (token_has_forbidden_chars(tok)) return false;

    static const char *const exact_flags[] = {
        "-w",
        "-Werror",
        "-cl-single-precision-constant",
        "-cl-denorms-are-zero",
        "-cl-opt-disable",
        "-cl-mad-enable",
        "-cl-no-signed-zeros",
        "-cl-unsafe-math-optimizations",
        "-cl-finite-math-only",
        "-cl-fast-relaxed-math",
        "-cl-uniform-work-group-size",
        "-cl-kernel-arg-info",
    };
    for (size_t i = 0u; i < sizeof(exact_flags) / sizeof(exact_flags[0]); ++i) {
        if (strcmp(tok, exact_flags[i]) == 0) return true;
    }

    if (strncmp(tok, "-cl-std=CL", 10u) == 0) {
        const char *ver = tok + 10u;
        return strcmp(ver, "1.1") == 0 || strcmp(ver, "1.2") == 0 || strcmp(ver, "2.0") == 0 ||
               strcmp(ver, "3.0") == 0;
    }
    if (strncmp(tok, "-D", 2u) == 0 && tok[2] != '\0') {
        const char *name = tok + 2u;
        if (!(isalpha((unsigned char)name[0]) || name[0] == '_')) return false;
        for (const char *p = name; *p; ++p) {
            if (*p == '=') break;
            if (!(isalnum((unsigned char)*p) || *p == '_')) return false;
        }
        return true;
    }
    if (strncmp(tok, "-I", 2u) == 0 && tok[2] != '\0') {
        return strstr(tok + 2u, "..") == NULL;
    }
    return false;
}

/* Options that ask for nothing here: aliasing rules have been fixed since OpenCL 1.1. */
static bool token_is_ignored_option(const char *tok) { return strcmp(tok, "-cl-strict-aliasing") == 0; }

static bool parse_option_tokens(const char *options, char tokens[GARNET_CL_MAX_OPT_TOKENS][GARNET_CL_MAX_OPT_LEN],
                                size_t *count_out) {
    *count_out = 0u;
    if (!options || options[0] == '\0') return true;

    const char *p = options;
    size_t joined = 0u; /* length of a "-D" or "-I" whose value is the next word, as OpenCL writes them */
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        const char *start = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        const size_t len = (size_t)(p - start);
        if (*count_out >= GARNET_CL_MAX_OPT_TOKENS || len >= GARNET_CL_MAX_OPT_LEN - joined) return false;
        char *dst = tokens[*count_out];
        memcpy(dst + joined, start, len);
        dst[joined + len] = '\0';
        if (joined == 0u && (strcmp(dst, "-D") == 0 || strcmp(dst, "-I") == 0)) {
            joined = len;
            continue;
        }
        joined = 0u;
        if (token_is_ignored_option(dst)) continue;
        if (!token_is_allowed_option(dst)) return false;
        (*count_out)++;
    }
    return joined == 0u;
}

bool garnet_cl_validate_build_options(const char *options) {
    char tokens[GARNET_CL_MAX_OPT_TOKENS][GARNET_CL_MAX_OPT_LEN];
    size_t count = 0u;
    return parse_option_tokens(options, tokens, &count);
}

bool garnet_cl_compiler_available(char *path_out, size_t path_cap) {
    char candidates[GARNET_CL_PROBE_MAX_CANDIDATES][GARNET_CL_PROBE_PATH_MAX];
    const char *opencl_env = NULL;
    const char *garnet_env = NULL;
    const char *path_env = NULL;
#ifdef GARNET_OPENCL_TEST_CLSPV_LOOKUP /* set by tests/Makefile only */
    opencl_env = getenv("GARNET_OPENCL_CLSPV");
    garnet_env = getenv("GARNET_CLSPV");
    path_env = getenv("PATH");
#endif
    const size_t n = garnet_cl_collect_clspv_candidates(opencl_env, garnet_env, path_env, candidates,
                                                        GARNET_CL_PROBE_MAX_CANDIDATES);
    for (size_t i = 0u; i < n; ++i) {
        struct stat st;
        const bool usable =
            strcmp(candidates[i], GARNET_CL_CLSPV_INSTALL_PATH) == 0
                ? garnet_cl_probe_trusted_exec("", candidates[i], 0)
                : stat(candidates[i], &st) == 0 && S_ISREG(st.st_mode) && access(candidates[i], X_OK) == 0;
        if (usable) {
            if (path_out && path_cap > 0u) snprintf(path_out, path_cap, "%s", candidates[i]);
            return true;
        }
    }
    return false;
}

static bool write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t written = 0u;
    while (written < len) {
        const ssize_t n = write(fd, p + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        written += (size_t)n;
    }
    return true;
}

cl_int garnet_cl_compile_opencl_c(const char *source, size_t source_len, const char *options, uint8_t **spirv_out,
                                  size_t *spirv_len_out, char *log_out, size_t log_cap) {
    if (spirv_out) *spirv_out = NULL;
    if (spirv_len_out) *spirv_len_out = 0u;
    if (log_out && log_cap > 0u) log_out[0] = '\0';

    if (!source || source_len == 0u || !spirv_out || !spirv_len_out) return CL_INVALID_VALUE;

    char opt_tokens[GARNET_CL_MAX_OPT_TOKENS][GARNET_CL_MAX_OPT_LEN];
    size_t opt_count = 0u;
    if (!parse_option_tokens(options, opt_tokens, &opt_count)) {
        if (log_out && log_cap > 0u) {
            snprintf(log_out, log_cap, "garnet-opencl: rejected unsafe or unsupported OpenCL build options");
        }
        return CL_INVALID_BUILD_OPTIONS;
    }

    char compiler_path[512];
    if (!garnet_cl_compiler_available(compiler_path, sizeof(compiler_path))) {
        if (log_out && log_cap > 0u) {
            snprintf(log_out, log_cap,
                     "garnet-opencl: online OpenCL C compiler (clspv) unavailable; it has to be installed at "
                     GARNET_CL_CLSPV_INSTALL_PATH " with every path component owned by root, not writable by "
                     "others and not a symlink. clCreateProgramWithIL with SPIR-V needs no compiler");
        }
        return CL_COMPILER_NOT_AVAILABLE;
    }

    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || tmpdir[0] == '\0') tmpdir = "/tmp";

    char src_path[512];
    char spv_path[512];
    if (snprintf(src_path, sizeof(src_path), "%s/garnet_cl_src_XXXXXX.cl", tmpdir) >= (int)sizeof(src_path) ||
        snprintf(spv_path, sizeof(spv_path), "%s/garnet_cl_spv_XXXXXX", tmpdir) >= (int)sizeof(spv_path)) {
        return CL_OUT_OF_HOST_MEMORY;
    }

    const int src_fd = mkstemps(src_path, 3);
    if (src_fd < 0) return CL_BUILD_PROGRAM_FAILURE;
    const int spv_fd = mkstemp(spv_path);
    if (spv_fd < 0) {
        close(src_fd);
        unlink(src_path);
        return CL_BUILD_PROGRAM_FAILURE;
    }
    close(spv_fd);

    const bool wrote = write_all_fd(src_fd, source, source_len);
    close(src_fd);
    if (!wrote) {
        unlink(src_path);
        unlink(spv_path);
        return CL_BUILD_PROGRAM_FAILURE;
    }

    int pipe_fds[2] = { -1, -1 };
    if (pipe(pipe_fds) != 0) {
        unlink(src_path);
        unlink(spv_path);
        return CL_BUILD_PROGRAM_FAILURE;
    }

    /* Build argv directly without any shell invocation */
    char *argv[GARNET_CL_MAX_OPT_TOKENS + 10u];
    size_t argc = 0u;
    argv[argc++] = compiler_path;
    argv[argc++] = src_path;
    argv[argc++] = "-o";
    argv[argc++] = spv_path;
    /* Without this clspv compiles get_global_offset() to 0 and ignores the enqueued offset. */
    static char global_offset_flag[] = "-global-offset";
    argv[argc++] = global_offset_flag;
    /* Without region offsets (which clspv otherwise emits only from CL2.0 on) a range above the
     * device's group-count limit cannot be split. */
    static char region_offsets_flag[] = "-cl-arm-non-uniform-work-group-size";
    argv[argc++] = region_offsets_flag;
    /* without it clspv refuses 8 and 16-component vectors, which every OpenCL version has */
    static char wide_vectors_flag[] = "-long-vector";
    argv[argc++] = wide_vectors_flag;
    /* Without NonUniform decoration, RADV lowers divergent VariablePointers selects with SMEM readfirstlane. */
    static char nonuniform_flag[] = "-decorate-nonuniform";
    argv[argc++] = nonuniform_flag;
    for (size_t i = 0u; i < opt_count; ++i) {
        argv[argc++] = opt_tokens[i];
    }
    argv[argc] = NULL;

    const pid_t pid = fork();
    if (pid < 0) {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        unlink(src_path);
        unlink(spv_path);
        return CL_BUILD_PROGRAM_FAILURE;
    }

    if (pid == 0) {
        close(pipe_fds[0]);
        dup2(pipe_fds[1], STDOUT_FILENO);
        dup2(pipe_fds[1], STDERR_FILENO);
        close(pipe_fds[1]);
        execv(compiler_path, argv);
        _exit(127);
    }

    close(pipe_fds[1]);
    size_t log_len = 0u;
    for (;;) {
        char buf[256];
        const ssize_t n = read(pipe_fds[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        if (log_out && log_cap > 1u && log_len < log_cap - 1u) {
            const size_t avail = (log_cap - 1u) - log_len;
            const size_t take = ((size_t)n < avail) ? (size_t)n : avail;
            memcpy(log_out + log_len, buf, take);
            log_len += take;
            log_out[log_len] = '\0';
        }
    }
    close(pipe_fds[0]);

    int wstatus = 0;
    while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {
    }

    unlink(src_path);
    if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
        unlink(spv_path);
        if (log_out && log_cap > 0u && log_out[0] == '\0') {
            snprintf(log_out, log_cap, "garnet-opencl: external clspv exited with status %d",
                     WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1);
        }
        return CL_BUILD_PROGRAM_FAILURE;
    }

    FILE *fp = fopen(spv_path, "rb");
    if (!fp) {
        unlink(spv_path);
        return CL_BUILD_PROGRAM_FAILURE;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || st.st_size <= 0 || (uint64_t)st.st_size > GARNET_CL_MAX_SPIRV_BYTES) {
        fclose(fp);
        unlink(spv_path);
        return CL_BUILD_PROGRAM_FAILURE;
    }
    const size_t spv_len = (size_t)st.st_size;
    uint8_t *spv_buf = (uint8_t *)malloc(spv_len);
    if (!spv_buf) {
        fclose(fp);
        unlink(spv_path);
        return CL_OUT_OF_HOST_MEMORY;
    }
    const size_t nread = fread(spv_buf, 1u, spv_len, fp);
    fclose(fp);
    unlink(spv_path);
    if (nread != spv_len) {
        free(spv_buf);
        return CL_BUILD_PROGRAM_FAILURE;
    }

    *spirv_out = spv_buf;
    *spirv_len_out = spv_len;
    return CL_SUCCESS;
}
