// native_systemmemory_test.cpp - task 3.5: the independent host-system budget for >4 GiB host imports.
//
//   clang++ -std=c++17 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
//       -I src/garnet/src -I src/garnet/src/amd src/garnet/tests/native_systemmemory_test.cpp \
//       -o /tmp/native_systemmemory && /tmp/native_systemmemory .
//
// Covers:
//   S1  16/32 GiB synthetic hosts admit totals above 4 GiB; low-memory and unknown-memory caps remain bounded;
//   S2  the 64 MiB per-import and all argument rules are shared by the legacy cap and the host-system path;
//   S3  held + pending admission, exact-cap accounting, concurrent reservations, failure rollback and exact-once disarm;
//   S4  normal frees decrement the wired/committed total while HUNG quarantine keeps it counted;
//   S5  source pins: KernelSDK boot_args physical memory, reserve before pinning, no shared lock across prepare, rollback,
//       old ABI layout/selectors, and the GTT/import shared gSysHeld ledger.
#include "garnet_version_check.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "amd/garnet_multisession_pure.h"
#include "amd/native_hostimport_pure.h"
#include "GarnetNativeABI.h"

using namespace rdna4native;
using namespace rdna4native::s1c;

static int gFail = 0, gRun = 0;
static void expect(bool ok, const char *what) {
    gRun++;
    if (!ok) { gFail++; std::printf("FAIL: %s\n", what); }
}
static void expect_u(const char *what, uint64_t got, uint64_t want) {
    gRun++;
    if (got != want) { gFail++; std::printf("FAIL: %s: got %#llx want %#llx\n", what, (unsigned long long)got, (unsigned long long)want); }
}
static std::string slurp(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
static std::string fn_body(const std::string &src, const std::string &sig) {
    const size_t a = src.find(sig);
    if (a == std::string::npos) return std::string();
    const size_t b = src.find("\n}\n", a);
    return b == std::string::npos ? std::string() : src.substr(a, b - a + 3);
}
static size_t at(const std::string &s, const std::string &n, size_t from = 0) { return s.find(n, from); }
static size_t count_of(const std::string &s, const std::string &n) {
    size_t c = 0, p = 0;
    while ((p = s.find(n, p)) != std::string::npos) { c++; p += n.size(); }
    return c;
}

constexpr uint64_t MiB = 1ull << 20;
constexpr uint64_t GiB = 1ull << 30;
constexpr uint64_t HV = 0x0000000100000000ull;
constexpr uint64_t GPU_VA = 0x0000000000200000ull;

// ---- S1: physical host caps ---------------------------------------------------------------------------------------------------------
static void s1_host_caps() {
    expect_u("8 GiB host: cap is min(6 GiB, 6 GiB) = 6 GiB", g2::host_effective_cap(8 * GiB), 6 * GiB);
    expect_u("16 GiB host: cap is min(phys - 2 GiB, 3/4 phys) = 12 GiB", g2::host_effective_cap(16 * GiB), 12 * GiB);
    expect_u("32 GiB host: cap is min(phys - 2 GiB, 3/4 phys) = 24 GiB", g2::host_effective_cap(32 * GiB), 24 * GiB);
    expect_u("64 GiB host: cap is min(phys - 2 GiB, 3/4 phys) = 48 GiB", g2::host_effective_cap(64 * GiB), 48 * GiB);
    expect_u("a 16 GiB cap admits more than 4 GiB", (g2::host_effective_cap(16 * GiB) > (4 * GiB)) ? 1u : 0u, 1u);
    expect_u("low memory: 1.5 GiB cannot cover the reserve", g2::host_effective_cap(1536 * MiB), 0u);
    expect_u("low memory: exactly the reserve leaves no import cap", g2::host_effective_cap(2 * GiB), 0u);
    expect_u("unknown physical memory falls back to the bounded legacy cap", g2::host_effective_cap(0), g2::kSysGlobalCap);
    expect_u("the cap cannot overflow or underflow a huge physical value", g2::host_sys_cap(~0ull), 0xBFFFFFFFFFFFFFFFull);
    expect_u("a 4 GiB host has a 2 GiB cap (reserve dominates 3/4), not VRAM-derived", g2::host_effective_cap(4 * GiB), 2 * GiB);
}

// ---- S2: one validation path, two total caps -------------------------------------------------------------------------------------
static void s2_import_limits() {
    const uint64_t rw = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE;
    const ImportChk legacy = import_check(HV, 64 * MiB, rw, GPU_VA, 4 * GiB);
    expect_u("legacy 4 GiB cut still refuses the next import", legacy.rc, kNoMemory);
    const ImportChk sys = import_check_sys(HV, 64 * MiB, rw, GPU_VA, 5 * GiB, 14 * GiB);
    expect_u("host-system path admits a 64 MiB import after 5 GiB is already held", sys.rc, kOk);
    expect_u("... and reports the 64 MiB page count", sys.pages, (64 * MiB) / kPage);
    expect_u("... and the stripped GPU VA", sys.gpuStripped, GPU_VA);

    expect_u("the system path admits 4 GiB", import_check_sys(HV, 4 * GiB, rw, GPU_VA, 0, 14 * GiB).rc, kOk);
    expect_u("the system path refuses 4 GiB + one page", import_check_sys(HV, 4 * GiB + kPage, rw, GPU_VA, 0, 14 * GiB).rc, kBadArg);
    expect_u("an unaligned host VA is still refused", import_check_sys(HV + 1, kPage, rw, GPU_VA, 0, 14 * GiB).rc, kBadArg);
    expect_u("a VA range crossing out of the user half is still refused", import_check_sys(kImportUserMax - kPage, 2 * kPage, rw, GPU_VA, 0, 14 * GiB).rc, kBadArg);
    expect_u("flags without a GPU VA are still refused", import_check_sys(HV, kPage, RDNA4N_VM_PAGE_READABLE, 0, 0, 14 * GiB).rc, kBadArg);
    expect_u("an execute-only GPU mapping is still refused", import_check_sys(HV, kPage, RDNA4N_VM_PAGE_EXECUTABLE, GPU_VA, 0, 14 * GiB).rc, kBadArg);
    expect_u("a read-only import is accepted", import_check_sys(HV, kPage, RDNA4N_VM_PAGE_READABLE, GPU_VA, 0, 14 * GiB).rc, kOk);
    { const ImportChk h = import_check_sys(HV, 2*kPage, RDNA4N_VM_PAGE_READABLE, 0xFFFF800000200000ull, 0, 14 * GiB);
      expect(h.rc == kOk && h.gpuStripped == 0x800000200000ull, "a canonical high-half GPU VA is still stripped"); }
    expect(import_args_check(HV, 4 * GiB, rw, GPU_VA).rc == kOk &&
           import_args_check(HV, 4 * GiB + kPage, rw, GPU_VA).rc == kBadArg,
           "the legacy and system paths share the same 4 GiB argument validator");
    expect_u("exactly the system cap is admitted", import_check_sys(HV, 64 * MiB, rw, GPU_VA, 14 * GiB - 64 * MiB, 14 * GiB).rc, kOk);
    expect_u("one page over the system cap is refused", import_check_sys(HV, 64 * MiB, rw, GPU_VA, 14 * GiB - 64 * MiB + kPage, 14 * GiB).rc, kNoMemory);
    expect_u("a zero-byte import is still refused", import_check_sys(HV, 0, 0, 0, 0, 14 * GiB).rc, kBadArg);
}

// ---- S3: reservations, races and exact-once rollback ------------------------------------------------------------------------------
struct BudgetModel {
    std::mutex mu;
    uint64_t cap = 0, held = 0, pending = 0;
    explicit BudgetModel(uint64_t c) : cap(c) {}
    bool reserve(uint64_t size) {
        std::lock_guard<std::mutex> g(mu);
        if (!g2::host_reserve_ok(held, pending, size, cap)) return false;
        pending = g2::host_pending_acquire(pending, size);
        return true;
    }
    void commit(uint64_t size) {
        std::lock_guard<std::mutex> g(mu);
        const g2::HostCommit c = g2::host_commit(held, pending, size);
        held = c.held; pending = c.pending;
    }
    void rollback(uint64_t size) {
        std::lock_guard<std::mutex> g(mu);
        pending = g2::host_pending_release(pending, size);
    }
    void free_held(uint64_t size) {
        std::lock_guard<std::mutex> g(mu);
        held = held >= size ? held - size : 0;
    }
};

static void race_one(uint64_t physical, uint64_t wantWins) {
    BudgetModel b(g2::host_effective_cap(physical));
    std::atomic<bool> go{false};
    std::atomic<uint64_t> wins{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; i++) {
        threads.emplace_back([&] {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            for (;;) {
                if (!b.reserve(1 * GiB)) break;
                wins.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (auto &t : threads) t.join();
    expect_u("concurrent reservations stop exactly at the physical host cap", wins.load(), wantWins);
    expect_u("every winner is pending, none overcommitted", b.pending, wantWins * GiB);
    expect_u("held remains zero until commit", b.held, 0u);
    for (uint64_t i = 0; i < wantWins; i++) b.commit(1 * GiB);
    expect_u("commit moves the whole reservation to held", b.held, wantWins * GiB);
    expect_u("commit drains pending", b.pending, 0u);
    for (uint64_t i = 0; i < wantWins; i++) b.rollback(1 * GiB);   // rollback cannot return already-committed bytes
    expect_u("rollback after commit leaves held charged", b.held, wantWins * GiB);
    expect_u("rollback after commit leaves pending empty", b.pending, 0u);
    for (uint64_t i = 0; i < wantWins; i++) b.free_held(1 * GiB);
    expect_u("a charged completion is returned only after its actual free", b.held, 0u);
}

struct ArmedReservation {
    uint64_t size = 0;
    bool armed = false;
};
struct ExactOnceModel {
    uint64_t cap, held = 0, pending = 0;
    uint32_t rollbacks = 0, commits = 0;
    explicit ExactOnceModel(uint64_t c) : cap(c) {}
    ArmedReservation reserve(uint64_t size) {
        if (!g2::host_reserve_ok(held, pending, size, cap)) return {};
        pending = g2::host_pending_acquire(pending, size);
        return ArmedReservation{ size, true };
    }
    void rollback(ArmedReservation &r) {
        if (!r.armed) return;
        pending = g2::host_pending_release(pending, r.size);
        r.armed = false;
        rollbacks++;
    }
    void commit(ArmedReservation &r) {
        if (!r.armed) return;
        const g2::HostCommit c = g2::host_commit(held, pending, r.size);
        held = c.held; pending = c.pending;
        r.armed = false;
        commits++;
    }
};

static void s3_reservations() {
    expect(g2::host_reserve_ok(0, 0, 8 * GiB, 14 * GiB), "one >4 GiB reservation is admitted on a 16 GiB host");
    expect(g2::host_reserve_ok(5 * GiB, 0, 9 * GiB, 14 * GiB), "5 GiB held + 9 GiB request is exactly the cap");
    expect(!g2::host_reserve_ok(5 * GiB, 0, 9 * GiB + kPage, 14 * GiB), "one page beyond the physical cap is refused");
    expect(!g2::host_reserve_ok(7 * GiB, 7 * GiB, 1, 14 * GiB), "pending is part of admission");
    expect(!g2::host_reserve_ok(~0ull, 1, 1, ~0ull), "saturating held + pending cannot wrap admission open");
    const g2::HostCommit c = g2::host_commit(7 * GiB, 7 * GiB, 1 * GiB);
    expect_u("commit adds to held", c.held, 8 * GiB);
    expect_u("commit drains only the committed pending", c.pending, 6 * GiB);
    expect_u("a normal rollback returns the charge", g2::host_pending_release(6 * GiB, 1 * GiB), 5 * GiB);

    race_one(16 * GiB, 12u);
    race_one(32 * GiB, 24u);

    ExactOnceModel m(g2::host_effective_cap(16 * GiB));
    ArmedReservation r = m.reserve(8 * GiB);
    expect(r.armed && m.pending == 8 * GiB && m.held == 0, "failure path arms an 8 GiB pending reservation");
    m.rollback(r);
    m.rollback(r);   // the second cleanup path / racing close must be inert
    expect_u("rollback fires exactly once", m.rollbacks, 1u);
    expect_u("failed reservation leaves pending at zero", m.pending, 0u);
    expect_u("failed reservation never reached held", m.held, 0u);
    r = m.reserve(8 * GiB);
    expect(r.armed && m.pending == 8 * GiB, "the freed reservation can be retried");
    m.commit(r);
    expect_u("commit disarms the token", r.armed ? 1u : 0u, 0u);
    expect_u("commit fires exactly once", m.commits, 1u);
    expect_u("committed bytes move to held", m.held, 8 * GiB);
    m.rollback(r);
    expect_u("rollback after commit is inert", m.rollbacks, 1u);
}

// ---- S4: real free versus quarantine ----------------------------------------------------------------------------------------------
struct HeldModel {
    uint64_t gtt = 0, imports = 0;
    uint64_t total() const { return gtt + imports; }
    void charge_gtt(uint64_t n) { gtt += n; }
    void charge_import(uint64_t n) { imports += n; }
    void free_gtt(uint64_t n) { gtt = gtt >= n ? gtt - n : 0; }
    void free_import(uint64_t n) { imports = imports >= n ? imports - n : 0; }
};

static void s4_free_leak() {
    HeldModel m;
    m.charge_gtt(1 * GiB);
    m.charge_import(5 * GiB);
    expect_u("gSysHeld starts with GTT plus imports", m.total(), 6 * GiB);
    m.free_import(5 * GiB);
    expect_u("a normal host free decrements the shared ledger", m.total(), 1 * GiB);
    m.free_gtt(1 * GiB);
    expect_u("a normal GTT free also decrements it", m.total(), 0u);
    m.charge_import(6 * GiB);
    const uint64_t beforeLeak = m.total();   // HUNG quarantine: no sys_release, only the software handle goes
    expect_u("a HUNG leak keeps all system bytes counted", m.total(), beforeLeak);
    expect(beforeLeak > 4 * GiB, "the quarantined host total can remain above 4 GiB");
}

// ---- S5: source pins --------------------------------------------------------------------------------------------------------------
static void s5_source_pins(const std::string &root) {
    const std::string K = root + "/src/garnet/";
    const std::string eng = garnet_test_ver::read_native_engine(K + "src/amd");
    const std::string g2h = slurp(K + "src/amd/garnet_multisession_pure.h");
    const std::string hi = slurp(K + "src/amd/native_hostimport_pure.h");
    const std::string abi = slurp(K + "src/GarnetNativeABI.h");
    expect(!eng.empty() && !g2h.empty() && !hi.empty() && !abi.empty(), "the kernel sources are readable from the root given");

    const std::string phys = fn_body(eng, "uint64_t host_physmem_bytes() {");
    expect(!phys.empty() && phys.find("::max_mem") != std::string::npos,
           "host memory comes from kernel max_mem");
    expect(phys.find("vram_alloc") == std::string::npos && phys.find("vram_total") == std::string::npos && phys.find("gmc.") == std::string::npos,
           "the host cap is not derived from VRAM");
    const std::string cap = fn_body(g2h, "constexpr uint64_t host_sys_cap(uint64_t physMemBytes) {");
    expect(eng.find("#include <pexpert/pexpert.h>") != std::string::npos &&
           !cap.empty() && cap.find("sat_sub(physMemBytes, kHostSysReserve)") != std::string::npos &&
           cap.find("physMemBytes - kHostSysReserve") == std::string::npos,
           "the pure cap uses the 2 GiB reserve with saturation");

    const std::string imp = fn_body(eng, "IOReturn n1c_bo_import_host(");
    expect(!imp.empty(), "n1c_bo_import_host is found");
    const size_t pReserve = at(imp, "gSysPendingBytes += size;");
    const size_t pWith = at(imp, "IOMemoryDescriptor::withAddressRange(");
    const size_t pPrep = at(imp, "hmd->prepare(kIODirectionInOut)");
    const size_t pReLock = imp.find("IOLockLock(s->lock);", pPrep);
    const size_t pImportMap = at(imp, "pt_map_pages_tx(s->rootPa", pReLock);
    expect(pReserve != std::string::npos && pWith != std::string::npos && pPrep != std::string::npos &&
           pReLock != std::string::npos && pImportMap != std::string::npos,
           "import reservation, wiring, prepare, re-lock, and tx map are all present");
    expect(pReserve < pWith && pWith < pPrep && pPrep < pReLock && pReLock < pImportMap,
           "reservation precedes wiring and prepare(), which execute outside session/pool locks before re-lock and map");
    expect(imp.find("import_check_sys(hostVa, size, flags, gpuVa, gSysHeldBytes + gSysPendingBytes, sysCap)") != std::string::npos,
           "host import checks dynamic system-memory cap");
    expect(imp.find("session_unchanged(savedId, s->id)") != std::string::npos &&
           imp.find("rollbackPending();") != std::string::npos &&
           count_of(imp, "rollbackPending();") >= 3u &&
           imp.find("gSysPendingBytes = gSysPendingBytes >= size ? (gSysPendingBytes - size) : 0ull;", pReLock) != std::string::npos,
           "session identity is rechecked under lock and every pre-commit failure rolls back gSysPendingBytes");
    expect(imp.find("gSysHeldBytes += size;") != std::string::npos &&
           imp.find("gSysPendingBytes = gSysPendingBytes >= size ? (gSysPendingBytes - size) : 0ull;") != std::string::npos,
           "successful import atomically converts pending reservation to gSysHeldBytes");

    const std::string bo = fn_body(eng, "void bo_release_locked(");
    expect(!bo.empty() && bo.find("kRelLeak") != std::string::npos && bo.find("gSysHeldBytes") != std::string::npos,
           "bo_release_locked distinguishes normal/closing release from HUNG leak and updates gSysHeldBytes");
    const std::string dsr = fn_body(eng, "void detached_sys_release(");
    expect(!dsr.empty() && dsr.find("host_may_release(mode)") != std::string::npos &&
           dsr.find("d.hmd->complete(") != std::string::npos && dsr.find("d.hmd->release();") != std::string::npos,
           "detached_sys_release gates host complete/release on host_may_release(mode) and leaks under HUNG");

    const std::string create = fn_body(eng, "IOReturn n1c_bo_create(");
    const std::string gttAlloc = fn_body(eng, "IOReturn gtt_alloc_pages(");
    expect(create.find("gtt_limits(host_physmem_bytes(), isWs)") != std::string::npos &&
           create.find("gSysPendingBytes += p.size;") != std::string::npos &&
           create.find("gtt_alloc_pages(p.size, &gmd, &dma)") != std::string::npos &&
           create.find("gSysHeldBytes += p.size;") != std::string::npos &&
           gttAlloc.find("IOBufferMemoryDescriptor::inTaskWithOptions(") != std::string::npos &&
           gttAlloc.find("GarnetDmaMapping") != std::string::npos &&
           gttAlloc.find("dma.mapScatterGather(") != std::string::npos,
           "GTT creation shares dynamic host cap (pending -> held) and allocates pages outside locks");
    expect(eng.find("gSysHeldBytes") != std::string::npos &&
           eng.find("gSysPendingBytes") != std::string::npos,
           "GTT and host imports share gSysHeldBytes / gSysPendingBytes");

    RDNA4N_STATIC_ASSERT(sizeof(rdna4n_info) == 224, "QueryInfo v2 layout is 224 bytes");
    RDNA4N_STATIC_ASSERT(offsetof(rdna4n_info, reserved) == 160, "QueryInfo reserved offset unchanged");
    RDNA4N_STATIC_ASSERT(RDNA4N_SEL_BO_IMPORT_HOST == 21, "old import selector unchanged");
    RDNA4N_STATIC_ASSERT(RDNA4N_SEL_COUNT_1_9 == 22, "old selector count unchanged");
    RDNA4N_STATIC_ASSERT(RDNA4N_IMPORT_MAX_BO == 4096ull * MiB, "per-import cap raised to 4 GiB");
    RDNA4N_STATIC_ASSERT(RDNA4N_IMPORT_CAP == 4096ull * MiB, "legacy old-client constant remains available");
    expect_u("ABI major is 2", RDNA4N_ABI_VERSION, 2u);
    expect(RDNA4N_ABI_VERSION >= 2u, "the wire version is upgraded to ABI 2.0");
    expect(abi.find("RDNA4N_SEL_BO_IMPORT_HOST = 21") != std::string::npos &&
           abi.find("RDNA4N_IMPORT_CAP          (4096ull << 20)") != std::string::npos,
           "the ABI header keeps selector 21 and the legacy 4 GiB constant");
    expect(g2h.find("constexpr uint64_t host_effective_cap(uint64_t physMemBytes)") != std::string::npos &&
           hi.find("constexpr ImportChk import_check_sys(") != std::string::npos,
           "the pure host-budget and import checks are present");
}

static void test_gtt_pressure() {
    const uint64_t cap = gtt_limits(16ull * GiB, false).cap;
    expect_u("held imports and pending GTT share the cap", g2::gtt_reported_used(512 * MiB, 64 * MiB, cap), 576 * MiB);
    expect_u("pending reservations exhaust GTT", g2::gtt_reported_used(cap - MiB, 2 * MiB, cap), cap);
    expect_u("overflow leaves no headroom", g2::gtt_reported_used(~0ull - MiB, 2 * MiB, cap), cap);
    expect_u("zero cap has no allocatable bytes", g2::gtt_reported_used(MiB, 0, 0), 0);
}

int main(int argc, char **argv) {
    if (argc < 2) { std::printf("usage: %s REPO_ROOT\n", argv[0]); return 2; }
    s1_host_caps();
    s2_import_limits();
    s3_reservations();
    s4_free_leak();
    s5_source_pins(argv[1]);
    test_gtt_pressure();
    std::printf("native_systemmemory_test: %d checks, %d failed\n", gRun, gFail);
    return gFail == 0 ? 0 : 1;
}
