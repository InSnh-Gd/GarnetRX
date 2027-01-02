#include <cstdio>
#include <cstdint>
#include <cstring>

#include "amd/garnet_boot_watchdog_pure.h"

static int gRun = 0;
static int gFail = 0;

static void check(bool ok, const char *name) {
	gRun++;
	if (!ok) {
		gFail++;
		std::printf("FAIL  %s\n", name);
	}
}

static uint32_t parse(const char *text) {
	return garnet_watchdog_parse_count(
		reinterpret_cast<const uint8_t *>(text),
		text ? std::strlen(text) : 0u
	);
}

int main() {
	check(std::strcmp(GARNET_WATCHDOG_VENDOR_GUID, "6E727447-6172-4E65-9452-65636F766572") == 0,
	      "vendor GUID");
	check(std::strcmp(GARNET_WATCHDOG_NVRAM_KEY,
	                  "6E727447-6172-4E65-9452-65636F766572:GarnetBootWatchdog") == 0,
	      "NVRAM key");
	check(kWatchdogParkThreshold == 2u, "park threshold");
	check(kWatchdogMaxCount == 99u, "maximum count");

	check(garnet_watchdog_parse_count(nullptr, 0u) == 0u, "NULL fails open");
	check(garnet_watchdog_parse_count(nullptr, 4u) == 0u, "NULL with length fails open");
	check(garnet_watchdog_parse_count(reinterpret_cast<const uint8_t *>(""), 0u) == 0u,
	      "empty fails open");
	check(parse("0") == 0u, "zero");
	check(parse("1") == 1u, "one");
	check(parse("2") == 2u, "two");
	check(parse("42") == 42u, "two digits");
	check(parse("99") == 99u, "maximum");
	check(parse("100") == 0u, "three digits fail open");
	check(parse("01") == 1u, "leading zero");
	check(parse(" 2 ") == 2u, "surrounding ASCII spaces");
	check(parse("\t\r\n7\n") == 7u, "surrounding whitespace");
	check(parse("9x") == 0u, "trailing garbage fails open");
	check(parse("x9") == 0u, "leading garbage fails open");
	check(parse("1 2") == 0u, "interior space fails open");
	check(parse("-1") == 0u, "negative fails open");
	check(parse("+1") == 0u, "plus sign fails open");
	check(parse("999999999999") == 0u, "overflow fails open");

	const uint8_t trailingNul[] = { '3', '\0' };
	check(garnet_watchdog_parse_count(trailingNul, sizeof(trailingNul)) == 3u,
	      "trailing NUL");
	const uint8_t trailingNulAndSpace[] = { '4', '\0', ' ', '\t' };
	check(garnet_watchdog_parse_count(trailingNulAndSpace, sizeof(trailingNulAndSpace)) == 4u,
	      "trailing NUL and whitespace");
	const uint8_t interiorNul[] = { '1', '\0', '2' };
	check(garnet_watchdog_parse_count(interiorNul, sizeof(interiorNul)) == 0u,
	      "interior NUL fails open");

	char text[4] = {};
	check(garnet_watchdog_format_count(0u, text, sizeof(text)) == 1u && std::strcmp(text, "0") == 0,
	      "format zero");
	check(garnet_watchdog_format_count(7u, text, sizeof(text)) == 1u && std::strcmp(text, "7") == 0,
	      "format one digit");
	check(garnet_watchdog_format_count(42u, text, sizeof(text)) == 2u && std::strcmp(text, "42") == 0,
	      "format two digits");
	check(garnet_watchdog_format_count(99u, text, sizeof(text)) == 2u && std::strcmp(text, "99") == 0,
	      "format maximum");
	check(garnet_watchdog_format_count(100u, text, sizeof(text)) == 0u, "format rejects >99");
	check(garnet_watchdog_format_count(5u, nullptr, 4u) == 0u, "format rejects NULL");
	check(garnet_watchdog_format_count(5u, text, 1u) == 0u, "format needs room for NUL");
	check(garnet_watchdog_format_count(42u, text, 2u) == 0u, "two digits need three bytes");

	WatchdogDecisionResult d = garnet_watchdog_decide(false, false, 0u);
	check(d.decision == kWatchdogDisabled && d.nextCount == 0u, "driver disabled");
	d = garnet_watchdog_decide(true, true, 2u);
	check(d.decision == kWatchdogBypassed && d.nextCount == 0u, "boot-arg bypass");
	d = garnet_watchdog_decide(true, false, 2u);
	check(d.decision == kWatchdogPark && d.nextCount == 0u, "park at threshold");
	d = garnet_watchdog_decide(true, false, 0u);
	check(d.decision == kWatchdogArm && d.nextCount == 1u, "arm 0 -> 1");
	d = garnet_watchdog_decide(true, false, 1u);
	check(d.decision == kWatchdogArm && d.nextCount == 2u, "arm 1 -> 2");

	check(garnet_boot_deadline_ms(false, 0u, false) == kBootDeadlineDefaultSec * 1000u,
	      "boot deadline default 30s");
	check(garnet_boot_deadline_ms(true, 0u, false) == 0u,
	      "boot deadline explicit 0 disables");
	check(garnet_boot_deadline_ms(false, 30u, true) == 0u,
	      "boot deadline bypassed when garnet-watchdog=0");
	check(garnet_boot_deadline_ms(true, 3u, false) == kBootDeadlineMinSec * 1000u,
	      "boot deadline clamps low to 10s");
	check(garnet_boot_deadline_ms(true, 999u, false) == kBootDeadlineMaxSec * 1000u,
	      "boot deadline clamps high to 120s");
	check(garnet_boot_deadline_ms(true, 45u, false) == 45000u,
	      "boot deadline passes through in-range value");

	check(garnet_boot_hang_reboot_enabled(false, 0u, false) == true,
	      "boot hang reboot default on");
	check(garnet_boot_hang_reboot_enabled(true, 1u, false) == true,
	      "boot hang reboot explicit on");
	check(garnet_boot_hang_reboot_enabled(true, 0u, false) == false,
	      "boot hang reboot explicit off");
	check(garnet_boot_hang_reboot_enabled(false, 1u, true) == false,
	      "boot hang reboot disabled by watchdog bypass");

	check(std::strcmp(garnet_boot_phase_name(kBootPhaseFbStart), "fb-start") == 0,
	      "phase name fb-start");
	check(std::strcmp(garnet_boot_phase_name(kBootPhaseStagePsp), "stage-psp") == 0,
	      "phase name stage-psp");
	check(std::strcmp(garnet_boot_phase_name(kBootPhaseComplete), "complete") == 0,
	      "phase name complete");
	check(std::strcmp(garnet_boot_phase_name(kBootPhaseFwMount), "fw-mount") == 0,
	      "phase name fw-mount");
	check(std::strcmp(garnet_boot_phase_name(999u), "unknown") == 0,
	      "phase name out of range");

	// Bounded boot deadline extension during BootKC external firmware mount waits.
	check(garnet_boot_deadline_with_fw_wait_ms(0u, false, 25000u) == 0u,
	      "disabled boot deadline stays 0 during fw mount wait");
	check(garnet_boot_deadline_with_fw_wait_ms(30000u, false, 25000u) == 55000u,
	      "default 30s deadline extends to 55s (< 60s) during 25s fw mount wait");
	check(garnet_boot_deadline_with_fw_wait_ms(15000u, true, 5000u) == 15000u,
	      "explicit garnet-boot-timeout is never extended during fw mount wait");
	check(garnet_boot_deadline_with_fw_wait_ms(110000u, false, 25000u) == kBootDeadlineMaxSec * 1000u,
	      "extended fw mount deadline clamps at kBootDeadlineMaxSec (120s)");

	check(garnet_watchdog_should_write_on_start(0u, false, false) == false,
	      "zero-wear steady state skips NVRAM write on normal boot");
	check(garnet_watchdog_should_write_on_start(0u, true, false) == true,
	      "eager boot-arg enables NVRAM write on boot");
	check(garnet_watchdog_should_write_on_start(1u, false, false) == true,
	      "prior armed count 1 still bumps 1 -> 2 on start");
	check(garnet_watchdog_should_write_on_start(2u, true, false) == false,
	      "parked count never writes on start");
	check(garnet_watchdog_should_write_on_start(1u, true, true) == false,
	      "bypass never writes on start");

	// P1-2: Cross-reboot NVRAM persistence proof gates PEHaltRestart auto-reboot.
	check(std::strcmp(GARNET_WATCHDOG_SIG_NVRAM_KEY,
	                  "6E727447-6172-4E65-9452-65636F766572:GarnetBootWatchdogSig") == 0,
	      "watchdog build-sig NVRAM key");
	check(!garnet_watchdog_persistence_proven(0u, false),
	      "uninitialized / non-persistent NVRAM is unproven");
	check(garnet_watchdog_persistence_proven(1u, false),
	      "non-zero persisted count read at start() proves persistence");
	check(garnet_watchdog_persistence_proven(0u, true),
	      "valid persisted Garnet build tag read at start() proves persistence");
	check(garnet_watchdog_persistence_proven(2u, true),
	      "both count and tag present proves persistence");

	check(!garnet_boot_hang_reboot_allowed(false, 0u, false, false),
	      "PEHaltRestart auto-reboot blocked when NVRAM persistence is unproven");
	check(!garnet_boot_hang_reboot_allowed(true, 1u, false, false),
	      "explicit hang-reboot=1 still blocked when NVRAM persistence is unproven");
	check(garnet_boot_hang_reboot_allowed(false, 0u, false, true),
	      "PEHaltRestart auto-reboot allowed when persistence is proven");
	check(!garnet_boot_hang_reboot_allowed(true, 0u, false, true),
	      "garnet-boot-hang-reboot=0 still disables reboot when proven");
	check(!garnet_boot_hang_reboot_allowed(false, 1u, true, true),
	      "garnet-watchdog=0 bypass still disables reboot when proven");

	// P1-3: Compact (osversion, GARNET_KEXT_BUILD) signature formatting, parsing, and per-build auto-arm.
	char sigA[kWatchdogSigMaxLen + 1u] {};
	char sigB[kWatchdogSigMaxLen + 1u] {};
	char sigC[kWatchdogSigMaxLen + 1u] {};
	check(garnet_watchdog_format_build_sig("25G332", "Darwin Kernel Version 25.4.0", 55u, sigA, sizeof(sigA)) == 9u &&
	      std::strcmp(sigA, "25G332/55") == 0,
	      "format build sig from osversion + build");
	check(garnet_watchdog_format_build_sig("25G400", "Darwin Kernel Version 25.5.0", 55u, sigB, sizeof(sigB)) == 9u &&
	      std::strcmp(sigB, "25G400/55") == 0,
	      "format build sig reflects OS update");
	check(garnet_watchdog_format_build_sig("25G332", "Darwin Kernel Version 25.4.0", 56u, sigC, sizeof(sigC)) == 9u &&
	      std::strcmp(sigC, "25G332/56") == 0,
	      "format build sig reflects kext build bump");
	check(garnet_watchdog_build_sig_changed(sigA, sigB), "OS version change detected");
	check(garnet_watchdog_build_sig_changed(sigA, sigC), "kext build change detected");
	check(!garnet_watchdog_build_sig_changed(sigA, sigA), "identical signature is unchanged");
	check(garnet_watchdog_build_sig_changed("", sigA), "missing stored sig triggers initial arm");
	check(!garnet_watchdog_build_sig_changed(sigA, ""), "empty current sig never triggers spurious write");

	// Early BootKC fallback (empty osversion -> deterministic hashed kernel version tag).
	char ksig1[kWatchdogSigMaxLen + 1u] {};
	char ksig2[kWatchdogSigMaxLen + 1u] {};
	char ksig3[kWatchdogSigMaxLen + 1u] {};
	check(garnet_watchdog_format_build_sig("", "Darwin Kernel Version 25.4.0: root:xnu-11417.101.15~1", 55u, ksig1, sizeof(ksig1)) > 0u &&
	      ksig1[0] == 'k',
	      "early BootKC empty osversion falls back to hashed kernel version tag");
	check(garnet_watchdog_format_build_sig("", "Darwin Kernel Version 25.4.0: root:xnu-11417.101.15~1", 55u, ksig2, sizeof(ksig2)) > 0u &&
	      std::strcmp(ksig1, ksig2) == 0,
	      "hashed kernel version tag is deterministic across reboots");
	check(garnet_watchdog_format_build_sig("", "Darwin Kernel Version 25.5.0: root:xnu-11417.120.1~1", 55u, ksig3, sizeof(ksig3)) > 0u &&
	      std::strcmp(ksig1, ksig3) != 0,
	      "hashed kernel version tag changes on macOS kernel point update");
	check(garnet_watchdog_format_build_sig("25G332", nullptr, 55u, sigA, 4u) == 0u,
	      "format rejects undersized output buffer");

	char parsed[kWatchdogSigMaxLen + 1u] {};
	const uint8_t rawGood[] = { ' ', '2', '5', 'G', '3', '3', '2', '/', '5', '5', '\0', '\n' };
	check(garnet_watchdog_parse_build_sig(rawGood, sizeof(rawGood), parsed, sizeof(parsed)) == 9u &&
	      std::strcmp(parsed, "25G332/55") == 0,
	      "parse valid persisted build sig with whitespace/NUL");
	check(garnet_watchdog_parse_build_sig(reinterpret_cast<const uint8_t *>(ksig1), std::strlen(ksig1), parsed, sizeof(parsed)) == std::strlen(ksig1),
	      "parse round-trips hashed kernel build sig");
	check(garnet_watchdog_parse_build_sig(reinterpret_cast<const uint8_t *>("25G332"), 6u, parsed, sizeof(parsed)) == 0u,
	      "parse rejects missing slash");
	check(garnet_watchdog_parse_build_sig(reinterpret_cast<const uint8_t *>("25G332/abc"), 10u, parsed, sizeof(parsed)) == 0u,
	      "parse rejects non-numeric build");
	check(garnet_watchdog_parse_build_sig(reinterpret_cast<const uint8_t *>("/55"), 3u, parsed, sizeof(parsed)) == 0u,
	      "parse rejects empty OS tag");
	check(garnet_watchdog_parse_build_sig(reinterpret_cast<const uint8_t *>("25G332/55/1"), 11u, parsed, sizeof(parsed)) == 0u,
	      "parse rejects multiple slashes");
	check(garnet_watchdog_parse_build_sig(reinterpret_cast<const uint8_t *>("25G 332/55"), 10u, parsed, sizeof(parsed)) == 0u,
	      "parse rejects interior whitespace");

	// Boot-args are part of the signature: a risky garnet-* option gets its own failure count.
	{
		const auto sigFor = [](const char *args, char (&out)[kWatchdogSigMaxLen + 1u]) {
			(void)garnet_watchdog_format_build_sig("25G332", nullptr, 55u, out, sizeof(out));
			return garnet_watchdog_append_args_hash(out, sizeof(out), args);
		};
		char base[kWatchdogSigMaxLen + 1u] {};
		char other[kWatchdogSigMaxLen + 1u] {};
		check(sigFor("-v garnet=1 garnet-hdmi21=0 keepsyms=1", base) == 18u, "signature carries an args hash");
		(void)sigFor("garnet-hdmi21=0  keepsyms=1 garnet=1", other);
		check(!garnet_watchdog_build_sig_changed(base, other), "argument order does not matter");
		(void)sigFor("-v garnet=1 garnet-hdmi21=0 debug=0x100", other);
		check(!garnet_watchdog_build_sig_changed(base, other), "unrelated boot-args do not matter");
		(void)sigFor("-v garnet=1 garnet-hdmi21=1 keepsyms=1", other);
		check(garnet_watchdog_build_sig_changed(base, other), "changed value is detected");
		(void)sigFor("garnet=1 garnet-hdmi21=0 garnet-dsc=1", other);
		check(garnet_watchdog_build_sig_changed(base, other), "added argument is detected");
		char swapA[kWatchdogSigMaxLen + 1u] {};
		(void)sigFor("garnet-a=1 garnet-b=0", swapA);
		(void)sigFor("garnet-a=0 garnet-b=1", other);
		check(garnet_watchdog_build_sig_changed(swapA, other), "values swapped between arguments are detected");
		(void)sigFor("garnet=1 rdna4-hdmi21=1", other);
		(void)sigFor("garnet=1", swapA);
		check(garnet_watchdog_build_sig_changed(swapA, other), "legacy argument names are covered");
		check(sigFor(nullptr, other) == 18u, "missing command line still gives a signature");

		char longest[kWatchdogSigMaxLen + 1u] {};
		(void)garnet_watchdog_format_build_sig("1234567890ABCDEF", nullptr, 0xFFFFFFFFu, longest, sizeof(longest));
		check(garnet_watchdog_append_args_hash(longest, sizeof(longest), "garnet=1") == 36u, "longest signature fits");
		char roundTrip[kWatchdogSigMaxLen + 1u] {};
		check(garnet_watchdog_parse_build_sig(reinterpret_cast<const uint8_t *>(longest), 36u,
		                                      roundTrip, sizeof(roundTrip)) == 36u &&
		      std::strcmp(longest, roundTrip) == 0, "longest signature round-trips");
		check(garnet_watchdog_parse_build_sig(reinterpret_cast<const uint8_t *>("25G332/55/0011zz33"), 18u,
		                                      roundTrip, sizeof(roundTrip)) == 0u, "bad args hash is rejected");

		// A signature written before this change is valid and simply differs.
		char old[kWatchdogSigMaxLen + 1u] {};
		check(garnet_watchdog_parse_build_sig(reinterpret_cast<const uint8_t *>("25G332/55"), 9u,
		                                      old, sizeof(old)) == 9u &&
		      garnet_watchdog_persistence_proven(0u, true) &&
		      garnet_watchdog_build_sig_changed(old, base), "older signature reads as changed");

		// Same steps as the driver's start(): stable machine, then a risky argument that panics.
		uint32_t nvCount = 0u, writes = 0u;
		char nvSig[kWatchdogSigMaxLen + 1u] {};
		std::strcpy(nvSig, base);
		const auto boot = [&](const char *args) {
			char cur[kWatchdogSigMaxLen + 1u] {};
			(void)sigFor(args, cur);
			const WatchdogDecisionResult wd = garnet_watchdog_decide(true, false, nvCount);
			if (wd.decision == kWatchdogPark) return false;
			if (garnet_watchdog_should_write_on_start(nvCount, false, false,
			                                          garnet_watchdog_build_sig_changed(nvSig, cur))) {
				nvCount = wd.nextCount;
				std::strcpy(nvSig, cur);
				++writes;
			}
			return true;
		};
		check(boot("garnet=1 garnet-hdmi21=0") && boot("garnet-hdmi21=0 garnet=1") && writes == 0u,
		      "unchanged arguments never write NVRAM");
		check(boot("garnet=1 garnet-hdmi21=1") && boot("garnet=1 garnet-hdmi21=1") &&
		      !boot("garnet=1 garnet-hdmi21=1"), "two failures after an argument change park the third boot");
	}

	// Per-build auto-arm NVRAM write policy (P1-3): 0 SPI writes in steady state, single write on build change.
	check(!garnet_watchdog_should_write_on_start(0u, false, false, false),
	      "steady state unchanged build performs 0 SPI writes");
	check(garnet_watchdog_should_write_on_start(0u, false, false, true),
	      "OS/kext build change triggers single arm write (0 -> 1)");
	check(!garnet_watchdog_should_write_on_start(0u, false, true, true),
	      "watchdog bypass suppresses write even on build change");
	check(!garnet_watchdog_should_write_on_start(2u, false, false, true),
	      "parked state never writes even on build change");

	// Emulated-NVRAM disk strike fallback (unproven persistence only).
	check(std::strcmp(GARNET_WATCHDOG_DISK_STRIKE_PATH,
	                  "/Library/Application Support/Garnet/.watchdog-unproven-strikes") == 0,
	      "disk strike fallback path");
	check(garnet_watchdog_effective_count(0u, false, 0u) == 0u,
	      "unproven NVRAM with 0 disk strikes stays 0");
	check(garnet_watchdog_effective_count(0u, false, 1u) == 1u,
	      "unproven NVRAM with 1 disk strike resolves to 1");
	check(garnet_watchdog_effective_count(0u, false, 2u) == 2u,
	      "unproven NVRAM with 2 disk strikes reaches park threshold");
	check(garnet_watchdog_effective_count(1u, false, 0u) == 1u,
	      "unproven NVRAM preserves higher NVRAM count");
	check(garnet_watchdog_effective_count(0u, true, 5u) == 0u,
	      "proven NVRAM remains authoritative over stale disk strike count");
	d = garnet_watchdog_decide(true, false, garnet_watchdog_effective_count(0u, false, 2u));
	check(d.decision == kWatchdogPark,
	      "2 disk strikes on unproven NVRAM parks cleanly");
	d = garnet_watchdog_decide(true, true, garnet_watchdog_effective_count(0u, false, 2u));
	check(d.decision == kWatchdogBypassed,
	      "garnet-watchdog=0 bypasses disk strike park");

	// Post-mount BootKC disk-strike re-check parks before PSP/GPU bring-up on unproven NVRAM.
	check(!garnet_watchdog_should_park_after_mount(false, false, 0u),
	      "post-mount re-check continues with 0 strikes on unproven NVRAM");
	check(!garnet_watchdog_should_park_after_mount(false, false, 1u),
	      "post-mount re-check continues with 1 strike on unproven NVRAM");
	check(garnet_watchdog_should_park_after_mount(false, false, 2u),
	      "post-mount re-check parks at 2 strikes on unproven NVRAM");
	check(garnet_watchdog_should_park_after_mount(false, false, 5u),
	      "post-mount re-check parks above threshold on unproven NVRAM");
	check(!garnet_watchdog_should_park_after_mount(false, true, 2u),
	      "post-mount re-check respects garnet-watchdog=0 bypass");
	check(!garnet_watchdog_should_park_after_mount(true, false, 5u),
	      "post-mount re-check keeps proven NVRAM authoritative over disk strikes");

	// Disk strike vnode validation rejects symlinks, non-root owners, group/world-writable modes, and oversized files.
	check(garnet_watchdog_disk_dir_vnode_ok(true, false, 0u, 0755u),
	      "root 0755 strike dir accepted");
	check(!garnet_watchdog_disk_dir_vnode_ok(true, true, 0u, 0755u),
	      "symlink strike dir rejected");
	check(!garnet_watchdog_disk_dir_vnode_ok(true, false, 501u, 0755u),
	      "non-root strike dir rejected");
	check(!garnet_watchdog_disk_dir_vnode_ok(true, false, 0u, 0775u),
	      "group-writable strike dir rejected");
	check(garnet_watchdog_disk_strike_vnode_ok(true, false, 0u, 0644u, 2u),
	      "root 0644 regular 2-byte strike file accepted");
	check(!garnet_watchdog_disk_strike_vnode_ok(true, true, 0u, 0644u, 2u),
	      "symlink strike file rejected");
	check(!garnet_watchdog_disk_strike_vnode_ok(false, false, 0u, 0644u, 2u),
	      "non-regular strike file rejected");
	check(!garnet_watchdog_disk_strike_vnode_ok(true, false, 501u, 0644u, 2u),
	      "non-root strike file rejected");
	check(!garnet_watchdog_disk_strike_vnode_ok(true, false, 0u, 0664u, 2u),
	      "group-writable strike file rejected");
	check(!garnet_watchdog_disk_strike_vnode_ok(true, false, 0u, 0644u, 0u),
	      "empty strike file rejected");
	check(!garnet_watchdog_disk_strike_vnode_ok(true, false, 0u, 0644u, 65u),
	      "oversized strike file rejected");

	// Disk strike record: "<count> <boot id> <build sig>"; a bare count is still accepted.
	{
		const auto rec = [](const char *t) {
			return garnet_watchdog_parse_strike_record(
				reinterpret_cast<const uint8_t *>(t), std::strlen(t));
		};
		const WatchdogStrikeRecord bare = rec("2\n");
		check(bare.count == 2u && bare.bootId == 0u && bare.sig[0] == '\0', "bare count record");
		const WatchdogStrikeRecord full = rec("3 00c0ffee 25A1/207\n");
		check(full.count == 3u && full.bootId == 0x00c0ffeeu &&
		      std::strcmp(full.sig, "25A1/207") == 0, "full record");
		const WatchdogStrikeRecord badId = rec("2 xyz 25A1/207\n");
		check(badId.count == 2u && badId.bootId == 0u && badId.sig[0] == '\0',
		      "damaged tail keeps the count");
		check(rec("x 00c0ffee 25A1/207").count == 0u, "non-numeric count reads as zero");
		check(garnet_watchdog_parse_strike_record(nullptr, 4u).count == 0u, "NULL record");

		check(garnet_watchdog_prior_strikes(full, 0x1234u, "25A1/207") == 3u,
		      "record from an earlier boot counts in full");
		check(garnet_watchdog_prior_strikes(full, 0x00c0ffeeu, "25A1/207") == 2u,
		      "strike already added by this boot is not a prior failure");
		check(garnet_watchdog_prior_strikes(full, 0x1234u, "25A1/208") == 0u,
		      "failures of a different build do not count");
		check(garnet_watchdog_prior_strikes(bare, 0x1234u, "25A1/207") == 2u,
		      "bare count applies to any build");
		check(garnet_watchdog_prior_strikes(WatchdogStrikeRecord {}, 0u, "") == 0u,
		      "empty record has no strikes");
	}

	// Data volume readiness: /Library exists on the sealed root before Data mounts.
	check(!garnet_watchdog_data_volume_ready(false, true, 1u, 2u), "missing directory is not ready");
	check(!garnet_watchdog_data_volume_ready(true, true, 1u, 1u),
	      "directory on the root volume is not ready");
	check(garnet_watchdog_data_volume_ready(true, true, 1u, 2u), "directory on another volume is ready");
	check(garnet_watchdog_data_volume_ready(true, true,
	                                        (26ull << 32) | 16777238ull,
	                                        (26ull << 32) | 16777233ull),
	      "distinct APFS mount f_fsid values mark Data volume ready");
	check(garnet_watchdog_data_volume_ready(true, false, 0u, 0u),
	      "presence decides when volume ids are unavailable");

	// Acceleration gate.
	{
		using S = WatchdogDiskStatus;
		using G = WatchdogAccelGate;
		constexpr uint32_t B = kWatchdogGateBudgetMs;
		const auto gate = [](bool proven, bool bypass, S st, uint32_t n, uint32_t waited) {
			return garnet_watchdog_accel_gate_step(proven, bypass, st, n, waited, kWatchdogGateBudgetMs);
		};
		check(gate(true, false, S::NotMounted, 0u, 0u) == G::Open, "proven NVRAM never waits");
		check(gate(true, false, S::Present, 9u, 0u) == G::Open, "proven NVRAM ignores disk strikes");
		check(gate(false, true, S::Present, 9u, 0u) == G::Open, "garnet-watchdog=0 bypasses the gate");
		check(gate(false, false, S::NotMounted, 0u, 0u) == G::Pending, "unmounted volume waits");
		check(gate(false, false, S::Unreadable, 0u, 0u) == G::Pending,
		      "unreadable directory is not taken for zero strikes");
		check(gate(false, false, S::Absent, 0u, 0u) == G::Open, "no strike file opens at once");
		check(gate(false, false, S::Untrusted, 0u, 0u) == G::Open, "untrusted file opens");
		check(gate(false, false, S::Present, 1u, 0u) == G::Open, "one prior failure opens");
		check(gate(false, false, S::Present, 2u, 0u) == G::Parked, "two prior failures park");
		check(gate(false, false, S::Present, 16u, B) == G::Parked, "known count wins at the deadline");
		check(gate(false, false, S::NotMounted, 0u, B - 1u) == G::Pending, "waits up to the budget");
		check(gate(false, false, S::NotMounted, 0u, B) == G::TimedOut, "unmounted at the deadline stays off");
		check(gate(false, false, S::Unreadable, 0u, B) == G::TimedOut, "unreadable at the deadline stays off");
		check(gate(false, false, S::Absent, 0u, B) == G::Open, "readable at the deadline opens");
	}
	check(garnet_watchdog_gate_poll_ms(0u) <= 25u, "first second polls quickly");

	// NVRAM write confirmation when IONVRAM-SYNCNOW-PROPERTY returns false.
	check(garnet_watchdog_nvram_write_ok(true, true, false), "set+sync succeeds without readback");
	check(garnet_watchdog_nvram_write_ok(true, false, true), "set+readback succeeds when syncnow returns false");
	check(!garnet_watchdog_nvram_write_ok(true, false, false), "set without sync or readback fails closed");
	check(!garnet_watchdog_nvram_write_ok(false, true, true), "failed setProperty always fails closed");

	std::printf("garnet_boot_watchdog_test: %d/%d checks passed, %d failed\n",
	            gRun - gFail, gRun, gFail);
	return gFail ? 1 : 0;
}
