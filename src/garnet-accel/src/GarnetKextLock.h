/* Lock order for registering C++ classes outside of a kext load.
 *
 * XNU loads a kext with its kext lock held and then takes the class lock in OSMetaClass::preModLoad().
 * postModLoad() takes the kext lock while the class lock is held. A thread that calls both by itself
 * therefore has to take the kext lock first, or it deadlocks with any kext that loads meanwhile.
 *
 * The kernel has functions for that recursive lock, but no kext may link against them. Their
 * addresses come from the symbol table of the boot collection, and the slide from the two
 * OSMetaClass functions that are linked. Both copies of this header are identical. */
#ifndef GARNET_KEXT_LOCK_H
#define GARNET_KEXT_LOCK_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace garnet_kext_lock {

constexpr char kBootKCPath[] = "/System/Library/KernelCollections/BootKernelExtensions.kc";
constexpr size_t kHeaderBytes = 256u * 1024u;
constexpr uint64_t kMaxFileBytes = 512ull << 20;
constexpr uint32_t kMaxSymbols = 1u << 20;
constexpr uint32_t kMaxStringBytes = 64u << 20;

struct Addresses {
    uint64_t lock = 0ull;
    uint64_t unlock = 0ull;
};

inline uint32_t le32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}
inline uint64_t le64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* Calls visit(command, its bytes, its size) for the load commands in `h`, until it returns true. */
template <typename Visit>
bool for_each_command(const uint8_t *h, size_t len, Visit visit) {
    if (len < 32u || le32(h) != 0xFEEDFACFu) return false;
    const uint32_t count = le32(h + 16u);
    size_t off = 32u;
    for (uint32_t i = 0u; i < count; ++i) {
        if (len - off < 8u) return false;
        const uint32_t size = le32(h + off + 4u);
        if (size < 8u || size > len - off) return false;
        if (visit(le32(h + off), h + off, size)) return true;
        off += size;
    }
    return false;
}

struct Symbol {
    const char *name;
    uint64_t addr;
};

/* Io: uint64_t size(); bool read(uint64_t off, void *dst, size_t len); void *alloc(size_t);
 * void free(void *, size_t). `live_pre` and `live_post` are the addresses of preModLoad() and
 * postModLoad() in the running kernel. */
template <typename Io>
bool resolve(Io &io, uint64_t live_pre, uint64_t live_post, Addresses &out) {
    const uint64_t file = io.size();
    if (file < 32u || file > kMaxFileBytes) return false;
    const auto fits = [file](uint64_t off, uint64_t len) { return off <= file && len <= file - off; };

    uint8_t *header = static_cast<uint8_t *>(io.alloc(kHeaderBytes));
    if (!header) return false;
    const auto header_at = [&](uint64_t off) -> size_t {
        if (off >= file) return 0u;
        const size_t len = file - off < kHeaderBytes ? static_cast<size_t>(file - off) : kHeaderBytes;
        return io.read(off, header, len) ? len : 0u;
    };
    uint64_t kernel = 0ull;
    uint32_t table[4] = {}; /* symbol offset, count, string offset, bytes */
    bool found = for_each_command(header, header_at(0u), [&](uint32_t cmd, const uint8_t *c, uint32_t size) {
        static constexpr char kKernel[] = "com.apple.kernel";
        if (cmd != 0x80000035u || size < 32u) return false; /* LC_FILESET_ENTRY */
        const uint32_t name = le32(c + 24u);
        if (name > size || size - name < sizeof(kKernel) || memcmp(c + name, kKernel, sizeof(kKernel)) != 0)
            return false;
        kernel = le64(c + 16u);
        return true;
    });
    found = found && for_each_command(header, header_at(kernel), [&](uint32_t cmd, const uint8_t *c, uint32_t size) {
        if (cmd != 0x2u || size < 24u) return false; /* LC_SYMTAB */
        for (uint32_t i = 0u; i < 4u; ++i) table[i] = le32(c + 8u + 4u * i);
        return true;
    });
    io.free(header, kHeaderBytes);
    if (!found || table[1] == 0u || table[1] > kMaxSymbols || table[3] == 0u || table[3] > kMaxStringBytes ||
        !fits(table[0], 16ull * table[1]) || !fits(table[2], table[3]))
        return false;

    Symbol want[4] = {{"__ZN11OSMetaClass10preModLoadEPKc", 0ull},
                      {"__ZN11OSMetaClass11postModLoadEPv", 0ull},
                      {"_OSKextResetPgoCountersLock", 0ull},
                      {"_OSKextResetPgoCountersUnlock", 0ull}};
    const size_t symbol_bytes = size_t{16u} * table[1];
    uint8_t *symbols = static_cast<uint8_t *>(io.alloc(symbol_bytes));
    uint8_t *strings = static_cast<uint8_t *>(io.alloc(table[3]));
    if (symbols && strings && io.read(table[0], symbols, symbol_bytes) && io.read(table[2], strings, table[3])) {
        for (uint32_t i = 0u; i < table[1]; ++i) {
            const uint8_t *s = symbols + size_t{16u} * i;
            const uint32_t name = le32(s);
            if ((s[4] & 0xEEu) != 0x0Eu || name >= table[3]) continue; /* defined in a section */
            for (Symbol &w : want) {
                const size_t len = strlen(w.name) + 1u;
                if (table[3] - name >= len && memcmp(strings + name, w.name, len) == 0) w.addr = le64(s + 8u);
            }
        }
    }
    if (symbols) io.free(symbols, symbol_bytes);
    if (strings) io.free(strings, table[3]);
    for (const Symbol &w : want)
        if (w.addr == 0ull) return false;
    const uint64_t slide = live_pre - want[0].addr;
    if (slide != live_post - want[1].addr || (slide & 0xFFFull) != 0ull) return false;
    out.lock = want[2].addr + slide;
    out.unlock = want[3].addr + slide;
    return true;
}

#ifdef KERNEL
/* Holds the kext lock while it exists. held() is false if the kernel has no such functions. */
class Guard {
public:
    Guard() {
        Addresses a;
        VnodeIo io;
        if (!io.open() ||
            !resolve(io, reinterpret_cast<uint64_t>(&OSMetaClass::preModLoad),
                     reinterpret_cast<uint64_t>(&OSMetaClass::postModLoad), a) ||
            !is_function(a.lock) || !is_function(a.unlock))
            return;
        unlock_ = reinterpret_cast<void (*)()>(a.unlock);
        reinterpret_cast<void (*)()>(a.lock)();
    }
    ~Guard() {
        if (unlock_) unlock_();
    }
    Guard(const Guard &) = delete;
    Guard &operator=(const Guard &) = delete;
    bool held() const { return unlock_ != nullptr; }

private:
    static bool is_function(uint64_t addr) {
        static constexpr uint8_t kPrologue[4] = {0x55u, 0x48u, 0x89u, 0xE5u};
        return memcmp(reinterpret_cast<const void *>(addr), kPrologue, sizeof(kPrologue)) == 0;
    }

    struct VnodeIo {
        vnode_t vp = nullptr;
        vfs_context_t ctx = vfs_context_current();
        uint64_t bytes = 0ull;

        ~VnodeIo() {
            if (vp) vnode_close(vp, FREAD, ctx);
        }
        bool open() {
            if (!ctx || vnode_open(kBootKCPath, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0) {
                vp = nullptr;
                return false;
            }
            struct vnode_attr va;
            VATTR_INIT(&va);
            VATTR_WANTED(&va, va_data_size);
            if (vnode_getattr(vp, &va, ctx) != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size)) return false;
            bytes = va.va_data_size;
            return true;
        }
        uint64_t size() const { return bytes; }
        void *alloc(size_t len) { return IOMalloc(len); }
        void free(void *p, size_t len) { IOFree(p, len); }
        bool read(uint64_t off, void *dst, size_t len) {
            for (size_t done = 0u; done < len;) {
                const size_t chunk = len - done > 0x100000u ? 0x100000u : len - done;
                int left = 0;
                if (vn_rdwr(UIO_READ, vp, static_cast<caddr_t>(dst) + done, static_cast<int>(chunk),
                            static_cast<off_t>(off + done), UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &left,
                            vfs_context_proc(ctx)) != 0 ||
                    static_cast<size_t>(left) >= chunk)
                    return false;
                done += chunk - static_cast<size_t>(left);
            }
            return true;
        }
    };

    void (*unlock_)() = nullptr;
};
#endif

} // namespace garnet_kext_lock

#endif /* GARNET_KEXT_LOCK_H */
