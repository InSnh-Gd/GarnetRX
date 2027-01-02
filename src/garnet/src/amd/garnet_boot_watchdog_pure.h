#pragma once

#include <stddef.h>
#include <stdint.h>

#define GARNET_WATCHDOG_VENDOR_GUID "6E727447-6172-4E65-9452-65636F766572"
#define GARNET_WATCHDOG_NVRAM_KEY \
	GARNET_WATCHDOG_VENDOR_GUID ":GarnetBootWatchdog"
#define GARNET_WATCHDOG_SIG_NVRAM_KEY \
	GARNET_WATCHDOG_VENDOR_GUID ":GarnetBootWatchdogSig"
#define GARNET_WATCHDOG_DISK_DIR \
	"/Library/Application Support/Garnet"
#define GARNET_WATCHDOG_DISK_STRIKE_PATH \
	GARNET_WATCHDOG_DISK_DIR "/.watchdog-unproven-strikes"
// Created by macOS on every Data volume; tells "not mounted yet" from "Garnet never wrote here".
#define GARNET_WATCHDOG_DATA_PROBE_DIR \
	"/Library/Application Support"

constexpr uint32_t kWatchdogParkThreshold = 2u;
constexpr uint32_t kWatchdogMaxCount = 99u;
constexpr size_t   kWatchdogSigMaxLen = 40u;
constexpr size_t   kWatchdogOsTagMaxLen = 16u;
constexpr uint64_t kWatchdogDiskStrikeMaxBytes = 64u;

enum WatchdogDecision : uint8_t {
	kWatchdogDisabled = 0u,
	kWatchdogBypassed = 1u,
	kWatchdogPark = 2u,
	kWatchdogArm = 3u,
};

struct WatchdogDecisionResult {
	WatchdogDecision decision;
	uint32_t nextCount;
};

inline bool garnet_watchdog_is_space(uint8_t c) {
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline uint32_t garnet_watchdog_parse_count(const uint8_t *bytes, size_t len) {
	if (!bytes || len == 0u) return 0u;

	size_t begin = 0u;
	size_t end = len;
	while (begin < end && garnet_watchdog_is_space(bytes[begin])) begin++;
	while (end > begin && (bytes[end - 1u] == '\0' || garnet_watchdog_is_space(bytes[end - 1u]))) end--;
	if (begin == end) return 0u;

	uint32_t count = 0u;
	size_t digits = 0u;
	for (size_t i = begin; i < end; i++) {
		const uint8_t c = bytes[i];
		if (c < '0' || c > '9' || ++digits > 2u) return 0u;
		count = count * 10u + static_cast<uint32_t>(c - '0');
	}
	return count <= kWatchdogMaxCount ? count : 0u;
}

inline size_t garnet_watchdog_format_count(uint32_t count, char *out, size_t outCap) {
	if (!out || outCap == 0u || count > kWatchdogMaxCount) return 0u;
	if (count >= 10u) {
		if (outCap < 3u) return 0u;
		out[0] = static_cast<char>('0' + count / 10u);
		out[1] = static_cast<char>('0' + count % 10u);
		out[2] = '\0';
		return 2u;
	}
	if (outCap < 2u) return 0u;
	out[0] = static_cast<char>('0' + count);
	out[1] = '\0';
	return 1u;
}

constexpr WatchdogDecisionResult garnet_watchdog_decide(
	bool driverEnabled,
	bool bypassArg,
	uint32_t storedCount
) {
	if (!driverEnabled) return { kWatchdogDisabled, 0u };
	if (bypassArg) return { kWatchdogBypassed, 0u };
	if (storedCount >= kWatchdogParkThreshold) return { kWatchdogPark, 0u };
	return {
		kWatchdogArm,
		storedCount < kWatchdogMaxCount ? storedCount + 1u : kWatchdogMaxCount,
	};
}

constexpr uint32_t kBootDeadlineDefaultSec = 30u;
constexpr uint32_t kBootDeadlineMinSec = 10u;
constexpr uint32_t kBootDeadlineMaxSec = 120u;

enum GarnetBootPhase : uint32_t {
	kBootPhaseIdle        = 0u,
	kBootPhaseFbStart     = 1u,
	kBootPhaseDriverStart = 2u,
	kBootPhaseMapBars     = 3u,
	kBootPhaseIpDiscovery = 4u,
	kBootPhaseVerifyBar0  = 5u,
	kBootPhaseStagePsp    = 6u,
	kBootPhaseRunStages   = 7u,
	kBootPhaseDcnAttach   = 8u,
	kBootPhaseWebkit      = 9u,
	kBootPhasePmInit      = 10u,
	kBootPhaseFbNotify    = 11u,
	kBootPhaseComplete    = 12u,
	kBootPhaseFwMount     = 13u,
};

constexpr const char *garnet_boot_phase_name(uint32_t phase) {
	switch (phase) {
	case kBootPhaseIdle:        return "idle";
	case kBootPhaseFbStart:     return "fb-start";
	case kBootPhaseDriverStart: return "driver-start";
	case kBootPhaseMapBars:     return "map-bars";
	case kBootPhaseIpDiscovery: return "ip-discovery";
	case kBootPhaseVerifyBar0:  return "verify-bar0";
	case kBootPhaseStagePsp:    return "stage-psp";
	case kBootPhaseRunStages:   return "run-stages";
	case kBootPhaseDcnAttach:   return "dcn-attach";
	case kBootPhaseWebkit:      return "webkit-hook";
	case kBootPhasePmInit:      return "pm-init";
	case kBootPhaseFbNotify:    return "fb-notify";
	case kBootPhaseComplete:    return "complete";
	case kBootPhaseFwMount:     return "fw-mount";
	default:                    return "unknown";
	}
}

// Compute kernel boot-hang deadline in milliseconds (0 disables the deadline timer).
constexpr uint32_t garnet_boot_deadline_ms(bool argPresent, uint32_t argSec, bool watchdogBypass) {
	if (watchdogBypass) return 0u;
	if (argPresent && argSec == 0u) return 0u;
	uint32_t sec = argPresent ? argSec : kBootDeadlineDefaultSec;
	if (sec < kBootDeadlineMinSec) sec = kBootDeadlineMinSec;
	if (sec > kBootDeadlineMaxSec) sec = kBootDeadlineMaxSec;
	return sec * 1000u;
}

// Bounded one-shot deadline extension for external BootKC VFS firmware mount waits.
// When the user did NOT explicitly override garnet-boot-timeout, adds fwWaitBudgetMs
// (clamped to kBootDeadlineMaxSec) so slow SATA/FileVault/APFS-replay mounts cannot
// falsely trip the 30s GPU-hang watchdog. Explicit overrides are never extended.
constexpr uint32_t garnet_boot_deadline_with_fw_wait_ms(
	uint32_t baseDeadlineMs,
	bool deadlineExplicit,
	uint32_t fwWaitBudgetMs
) {
	if (baseDeadlineMs == 0u) return 0u;
	if (deadlineExplicit) return baseDeadlineMs;
	const uint64_t sum = static_cast<uint64_t>(baseDeadlineMs) + static_cast<uint64_t>(fwWaitBudgetMs);
	const uint64_t maxMs = static_cast<uint64_t>(kBootDeadlineMaxSec) * 1000ull;
	return static_cast<uint32_t>(sum < maxMs ? sum : maxMs);
}

constexpr bool garnet_boot_hang_reboot_enabled(bool argPresent, uint32_t argVal, bool watchdogBypass) {
	if (watchdogBypass) return false;
	return !argPresent || argVal != 0u;
}

// Cross-reboot persistence proof (P1-2): allow PEHaltRestart auto-reboot ONLY
// when Garnet observed a non-zero persisted count or valid Garnet build tag
// read from NVRAM at start() before any write on the current boot.
constexpr bool garnet_watchdog_persistence_proven(
	uint32_t storedCountAtStart,
	bool storedSigValidAtStart
) {
	return storedCountAtStart > 0u || storedSigValidAtStart;
}

constexpr bool garnet_boot_hang_reboot_allowed(
	bool argPresent,
	uint32_t argVal,
	bool watchdogBypass,
	bool persistenceProven
) {
	return persistenceProven && garnet_boot_hang_reboot_enabled(argPresent, argVal, watchdogBypass);
}

inline bool garnet_watchdog_sig_char_ok(uint8_t c) {
	return (c >= '0' && c <= '9') ||
	       (c >= 'A' && c <= 'Z') ||
	       (c >= 'a' && c <= 'z') ||
	       c == '.' || c == '_' || c == '-';
}

inline uint32_t garnet_watchdog_fnv1a32(const char *s) {
	uint32_t h = 2166136261u;
	if (!s) return h;
	for (const uint8_t *p = reinterpret_cast<const uint8_t *>(s); *p != 0u; ++p) {
		h ^= static_cast<uint32_t>(*p);
		h *= 16777619u;
	}
	return h;
}

// Format compact `(osversion, kextBuild)` signature as `<osTag>/<build>` (or
// `k<fnv1a32>/<build>` when only the kernel version string is available at early boot).
inline size_t garnet_watchdog_format_build_sig(
	const char *osVersion,
	const char *kernelVersion,
	uint32_t kextBuild,
	char *out,
	size_t outCap
) {
	if (!out || outCap < 6u) return 0u;

	char tag[kWatchdogOsTagMaxLen + 1u] {};
	size_t tagLen = 0u;
	if (osVersion && osVersion[0] != '\0') {
		bool clean = true;
		size_t n = 0u;
		while (osVersion[n] != '\0') {
			if (n >= kWatchdogOsTagMaxLen ||
			    !garnet_watchdog_sig_char_ok(static_cast<uint8_t>(osVersion[n]))) {
				clean = false;
				break;
			}
			tag[n] = osVersion[n];
			++n;
		}
		if (clean && n > 0u) {
			tagLen = n;
		}
	}
	if (tagLen == 0u) {
		if (kernelVersion && kernelVersion[0] != '\0') {
			static constexpr char kHex[] = "0123456789abcdef";
			const uint32_t h = garnet_watchdog_fnv1a32(kernelVersion);
			tag[0] = 'k';
			for (size_t i = 0u; i < 8u; ++i) {
				tag[1u + i] = kHex[(h >> ((7u - i) * 4u)) & 0xFu];
			}
			tagLen = 9u;
		} else {
			tag[0] = 'u';
			tag[1] = '0';
			tagLen = 2u;
		}
	}

	char revDigits[12] {};
	size_t dLen = 0u;
	uint32_t b = kextBuild;
	do {
		revDigits[dLen++] = static_cast<char>('0' + (b % 10u));
		b /= 10u;
	} while (b != 0u && dLen < sizeof(revDigits));

	const size_t total = tagLen + 1u + dLen;
	if (total > kWatchdogSigMaxLen || total + 1u > outCap) return 0u;

	for (size_t i = 0u; i < tagLen; ++i) out[i] = tag[i];
	out[tagLen] = '/';
	for (size_t i = 0u; i < dLen; ++i) out[tagLen + 1u + i] = revDigits[dLen - 1u - i];
	out[total] = '\0';
	return total;
}

// Append `/<hash>` of the garnet boot-args (and their legacy rdna4 names) to a signature, so that
// turning on an option starts a new failure count. Argument order does not matter: each argument is
// hashed on its own, mixed, and added up.
inline size_t garnet_watchdog_append_args_hash(char *sig, size_t cap, const char *cmdline) {
	if (!sig) return 0u;
	size_t len = 0u;
	while (len < cap && sig[len] != '\0') ++len;
	if (len == 0u || len + 10u > cap) return 0u;

	uint32_t sum = 0u;
	const char *p = cmdline ? cmdline : "";
	while (*p != '\0') {
		while (garnet_watchdog_is_space(static_cast<uint8_t>(*p))) ++p;
		const char *tok = p;
		uint32_t h = 2166136261u;
		for (; *p != '\0' && !garnet_watchdog_is_space(static_cast<uint8_t>(*p)); ++p) {
			h = (h ^ static_cast<uint8_t>(*p)) * 16777619u;
		}
		const auto startsWith = [tok](const char *prefix) {
			size_t i = 0u;
			while (prefix[i] != '\0' && tok[i] == prefix[i]) ++i;
			return prefix[i] == '\0';
		};
		if (!startsWith("garnet") && !startsWith("rdna4")) continue;
		h = (h ^ (h >> 16u)) * 0x85ebca6bu;
		h = (h ^ (h >> 13u)) * 0xc2b2ae35u;
		sum += h ^ (h >> 16u);
	}

	sig[len] = '/';
	for (size_t i = 0u; i < 8u; ++i) {
		sig[len + 1u + i] = "0123456789abcdef"[(sum >> ((7u - i) * 4u)) & 0xFu];
	}
	sig[len + 9u] = '\0';
	return len + 9u;
}

// Parse and validate a persisted `<tag>/<build>[/<args hash>]` signature. Signatures without the
// hash come from older drivers and are valid.
inline size_t garnet_watchdog_parse_build_sig(
	const uint8_t *bytes,
	size_t len,
	char *out,
	size_t outCap
) {
	if (out && outCap > 0u) out[0] = '\0';
	if (!bytes || len == 0u || !out || outCap < 4u) return 0u;

	size_t begin = 0u;
	size_t end = len;
	while (begin < end && garnet_watchdog_is_space(bytes[begin])) ++begin;
	while (end > begin && (bytes[end - 1u] == '\0' || garnet_watchdog_is_space(bytes[end - 1u]))) --end;
	if (begin == end) return 0u;

	const size_t trimmed = end - begin;
	if (trimmed > kWatchdogSigMaxLen || trimmed + 1u > outCap) return 0u;

	size_t core = trimmed; // length of `<tag>/<build>`
	if (trimmed > 9u && bytes[end - 9u] == '/') {
		bool hex = true, second = false;
		for (size_t i = end - 8u; i < end; ++i) {
			const uint8_t c = bytes[i];
			hex = hex && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
		}
		for (size_t i = begin; i < end - 9u; ++i) second = second || bytes[i] == '/';
		if (hex && second) core = trimmed - 9u;
	}

	size_t slashPos = core;
	for (size_t i = 0u; i < core; ++i) {
		if (bytes[begin + i] == '/') {
			if (slashPos != core) return 0u; // multiple slashes
			slashPos = i;
		}
	}
	if (slashPos == 0u || slashPos > kWatchdogOsTagMaxLen || slashPos + 1u >= core) return 0u;

	const size_t buildDigits = core - (slashPos + 1u);
	if (buildDigits == 0u || buildDigits > 10u) return 0u;

	for (size_t i = 0u; i < slashPos; ++i) {
		if (!garnet_watchdog_sig_char_ok(bytes[begin + i])) return 0u;
	}
	for (size_t i = slashPos + 1u; i < core; ++i) {
		const uint8_t c = bytes[begin + i];
		if (c < '0' || c > '9') return 0u;
	}

	for (size_t i = 0u; i < trimmed; ++i) {
		out[i] = static_cast<char>(bytes[begin + i]);
	}
	out[trimmed] = '\0';
	return trimmed;
}

inline bool garnet_watchdog_build_sig_changed(const char *storedSig, const char *currentSig) {
	if (!currentSig || currentSig[0] == '\0') return false;
	if (!storedSig || storedSig[0] == '\0') return true;
	size_t i = 0u;
	while (storedSig[i] != '\0' && currentSig[i] != '\0') {
		if (storedSig[i] != currentSig[i]) return true;
		++i;
	}
	return storedSig[i] != currentSig[i];
}

// Zero-wear NVRAM policy (default on macOS 26): avoid writing UEFI SPI flash
// on steady-state healthy boots. Write during start() ONLY when a prior armed
// counter (>= 1) is present, the (osversion, kextBuild, boot-args) signature changed (P1-3),
// or garnet-watchdog-eager=1 is explicitly set.
constexpr bool garnet_watchdog_should_write_on_start(
	uint32_t storedCount,
	bool eagerArg,
	bool watchdogBypass,
	bool buildSigChanged = false
) {
	if (watchdogBypass) return false;
	if (storedCount >= kWatchdogParkThreshold) return false;
	return eagerArg || storedCount > 0u || buildSigChanged;
}

// Emulated-NVRAM persistent disk strike fallback: when NVRAM persistence across
// reboot is unproven (e.g. RAM-only emulated UEFI NVRAM), combine the disk
// strike counter with the NVRAM counter so repeated hard-reset boot loops park
// cleanly at kWatchdogParkThreshold. Proven NVRAM remains authoritative.
constexpr uint32_t garnet_watchdog_effective_count(
	uint32_t nvramCount,
	bool persistenceProven,
	uint32_t diskStrikeCount
) {
	if (persistenceProven) return nvramCount;
	return (diskStrikeCount > nvramCount) ? diskStrikeCount : nvramCount;
}

// Re-evaluate emulated-NVRAM disk strikes after the root filesystem mounts
// (BootKC start() runs before /Library/Application Support/Garnet is mounted).
// Proven NVRAM remains authoritative and garnet-watchdog=0 still bypasses.
constexpr bool garnet_watchdog_should_park_after_mount(
	bool persistenceProven,
	bool bypassArg,
	uint32_t diskStrikeCount
) {
	if (persistenceProven || bypassArg) return false;
	return garnet_watchdog_decide(
		true, false, garnet_watchdog_effective_count(0u, false, diskStrikeCount)
	).decision == kWatchdogPark;
}

// Validate vnode ownership, type, permissions, and bounded size for the disk
// strike directory or regular file before reading it in kernel context.
constexpr bool garnet_watchdog_disk_dir_vnode_ok(
	bool isDir,
	bool isSymlink,
	uint32_t uid,
	uint32_t mode
) {
	return isDir && !isSymlink && uid == 0u && (mode & 0022u) == 0u;
}

constexpr bool garnet_watchdog_disk_strike_vnode_ok(
	bool isReg,
	bool isSymlink,
	uint32_t uid,
	uint32_t mode,
	uint64_t size
) {
	return isReg && !isSymlink && uid == 0u && (mode & 0022u) == 0u &&
	       size > 0u && size <= kWatchdogDiskStrikeMaxBytes;
}

// Contents of the disk strike file: "<count> [<boot id: 8 hex digits> [<build signature>]]".
// The recovery daemon counts a boot as failed as soon as it starts and takes the strike back
// once the desktop is healthy, so the record names the boot that wrote it: the kernel may read
// the file before or after the daemon ran on this boot. A bare count is valid and always counts.
struct WatchdogStrikeRecord {
	uint32_t count { 0u };
	uint32_t bootId { 0u };
	char sig[kWatchdogSigMaxLen + 1u] {};
};

inline WatchdogStrikeRecord garnet_watchdog_parse_strike_record(const uint8_t *bytes, size_t len) {
	WatchdogStrikeRecord rec {};
	if (!bytes) return rec;
	size_t pos = 0u;
	const auto next = [&](size_t &tokLen) -> const uint8_t * {
		while (pos < len && garnet_watchdog_is_space(bytes[pos])) ++pos;
		const size_t start = pos;
		while (pos < len && bytes[pos] != '\0' && !garnet_watchdog_is_space(bytes[pos])) ++pos;
		tokLen = pos - start;
		return bytes + start;
	};
	size_t n = 0u;
	const uint8_t *tok = next(n);
	rec.count = garnet_watchdog_parse_count(tok, n);
	tok = next(n);
	if (n != 8u) return rec;
	uint32_t id = 0u;
	for (size_t i = 0u; i < 8u; ++i) {
		const uint8_t c = tok[i];
		if (c >= '0' && c <= '9') id = (id << 4u) | static_cast<uint32_t>(c - '0');
		else if (c >= 'a' && c <= 'f') id = (id << 4u) | static_cast<uint32_t>(c - 'a' + 10);
		else return rec;
	}
	rec.bootId = id;
	tok = next(n);
	(void)garnet_watchdog_parse_build_sig(tok, n, rec.sig, sizeof(rec.sig));
	return rec;
}

// Failed boots before this one, for the driver and OS that are running now.
inline uint32_t garnet_watchdog_prior_strikes(
	const WatchdogStrikeRecord &rec,
	uint32_t thisBootId,
	const char *currentSig
) {
	if (rec.sig[0] != '\0' && garnet_watchdog_build_sig_changed(rec.sig, currentSig)) return 0u;
	const bool countedThisBoot = rec.bootId != 0u && rec.bootId == thisBootId;
	return (countedThisBoot && rec.count > 0u) ? rec.count - 1u : rec.count;
}

enum class WatchdogDiskStatus : uint8_t {
	NotMounted = 0u, // the volume holding /Library is not up yet
	Unreadable,      // volume is up, but the directory or file returned an error
	Absent,          // volume is up and there is no strike file
	Untrusted,       // symlink, wrong owner, writable by others, or bad size
	Present,
};

constexpr const char *garnet_watchdog_disk_status_name(WatchdogDiskStatus s) {
	switch (s) {
	case WatchdogDiskStatus::NotMounted: return "not-mounted";
	case WatchdogDiskStatus::Unreadable: return "unreadable";
	case WatchdogDiskStatus::Absent:     return "absent";
	case WatchdogDiskStatus::Untrusted:  return "untrusted";
	case WatchdogDiskStatus::Present:    return "present";
	}
	return "unknown";
}

// macOS mounts the sealed root first and the Data volume, where /Library really lives, later.
// A directory found on the root volume is only the mount point.
constexpr bool garnet_watchdog_data_volume_ready(
	bool dirExists,
	bool fsidsKnown,
	uint64_t rootFsid,
	uint64_t dirFsid
) {
	return dirExists && (!fsidsKnown || rootFsid != dirFsid);
}

// GPU acceleration is offered to WindowServer only when the gate is Open.
enum class WatchdogAccelGate : uint8_t {
	Pending = 0u,
	Open,
	Parked,   // too many failed boots: basic display only
	TimedOut, // the count could not be read in time: basic display only, count untouched
};

constexpr const char *garnet_watchdog_accel_gate_name(WatchdogAccelGate g) {
	switch (g) {
	case WatchdogAccelGate::Pending:  return "pending";
	case WatchdogAccelGate::Open:     return "open";
	case WatchdogAccelGate::Parked:   return "parked";
	case WatchdogAccelGate::TimedOut: return "timeout";
	}
	return "unknown";
}

// Same ceiling as the external firmware loader uses for a slow Data mount. The boot sequencer
// also limits it to what is left of its own hold cap.
constexpr uint32_t kWatchdogGateBudgetMs = 25000u;

constexpr uint32_t garnet_watchdog_gate_poll_ms(uint32_t waitedMs) {
	return waitedMs < 1000u ? 20u : 100u;
}

constexpr WatchdogAccelGate garnet_watchdog_accel_gate_step(
	bool persistenceProven,
	bool bypassArg,
	WatchdogDiskStatus status,
	uint32_t priorStrikes,
	uint32_t waitedMs,
	uint32_t budgetMs
) {
	if (persistenceProven || bypassArg) return WatchdogAccelGate::Open;
	switch (status) {
	case WatchdogDiskStatus::Present:
		return garnet_watchdog_should_park_after_mount(false, false, priorStrikes)
			? WatchdogAccelGate::Parked : WatchdogAccelGate::Open;
	case WatchdogDiskStatus::Absent:
	case WatchdogDiskStatus::Untrusted:
		return WatchdogAccelGate::Open;
	case WatchdogDiskStatus::NotMounted:
	case WatchdogDiskStatus::Unreadable:
		break;
	}
	return waitedMs >= budgetMs ? WatchdogAccelGate::TimedOut : WatchdogAccelGate::Pending;
}

// IONVRAM-SYNCNOW-PROPERTY is a command property on macOS 26 / OpenCore IODTNVRAM
// that can return false even after setProperty() stored the variable; confirm via read-back.
constexpr bool garnet_watchdog_nvram_write_ok(bool setOk, bool syncOk, bool readBackMatch) {
	return setOk && (syncOk || readBackMatch);
}
