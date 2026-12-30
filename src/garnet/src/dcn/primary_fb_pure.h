// primary_fb_pure.h — mode, pixel-format, DDC, and aperture helpers for GarnetPrimaryFramebuffer.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "dcn41_gamma_pure.h"
#include "display_state_pure.h"
#include "edid_modes_pure.h"

namespace rdna4fbprimary {

constexpr size_t kMaxInstalledModes = 1024u;
constexpr uint32_t kDetailedTimingModeIdBit = 0x80000000u;
// Positive non-colliding sibling mode ID flag for built-in DisplayID / CVT-RB2 HDR10 modes
// (bit 31 stays 0 so it never collides with CoreDisplay's 0x80001xxx installed IDs).
constexpr uint32_t kBuiltinHdrModeFlag = 0x00010000u;

// IODisplayScalerInformation limits published when scaled HiDPI is active
// (default ON when desktop Metal is backed; `garnet-scaler=0` disables):
// up/down-sampling up to 7680x4320 (covers scale-resolutions-4k through 6720x3780 plus 5K/6K/8K),
// without StretchOnly (0x1) or Inset (0x10); 4-way Rotate (0x20) is gated by `allowRotate`
// (default-ON `garnet-rotate=1`; `garnet-rotate=0` disables).
constexpr uint32_t kScalerMaxHorizontalPixels = 7680u;
constexpr uint32_t kScalerMaxVerticalPixels   = 4320u;
constexpr uint32_t kScalerMaxRotatedDimension = 7680u;
constexpr uint32_t kScalerFeatureUpSample     = 0x00000002u; // kIOScaleCanUpSamplePixels
constexpr uint32_t kScalerFeatureDownSample   = 0x00000004u; // kIOScaleCanDownSamplePixels
constexpr uint32_t kScalerFeatureRotate       = 0x00000020u; // kIOScaleCanRotate
constexpr uint32_t kProbeOptionSetTransform   = 0x00000400u; // kIOFBSetTransform (IOFBProbeOptions bit 10)

// IOGraphics display transform / VRR attribute selectors and 4-way rotation flags.
constexpr uint32_t kFbAttrTransform = 0x7472666du; // 'trfm' (kIOFBTransformAttribute)
constexpr uint32_t kFbAttrVrr       = 0x7672723fu; // 'vrr?' (kIOFBVariableRefreshRate)
constexpr uint32_t kRangeSupportsSeparateSyncs        = 0x00000001u;
constexpr uint32_t kRangeSupportsVariableRefreshRate  = 0x00000010u;

constexpr uint32_t kRotateFlagsMask = 0x000000f0u; // kIOScaleRotateFlags / kIOFBRotateFlags
constexpr uint32_t kRotateSwapAxes  = 0x00000010u; // kIOScaleSwapAxes
constexpr uint32_t kRotateInvertX   = 0x00000020u; // kIOScaleInvertX
constexpr uint32_t kRotateInvertY   = 0x00000040u; // kIOScaleInvertY
constexpr uint32_t kRotate0         = 0x00000000u; // 0 deg
constexpr uint32_t kRotate90        = kRotateSwapAxes | kRotateInvertX; // 0x30 (90 deg)
constexpr uint32_t kRotate180       = kRotateInvertX  | kRotateInvertY; // 0x60 (180 deg)
constexpr uint32_t kRotate270       = kRotateSwapAxes | kRotateInvertY; // 0x50 (270 deg)

constexpr bool rotate_boot_arg_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

constexpr bool rotate_flags_valid(uint32_t flags) {
	return flags == kRotate0 || flags == kRotate90 ||
	       flags == kRotate180 || flags == kRotate270;
}

constexpr bool rotate_swaps_axes(uint32_t flags) {
	return flags == kRotate90 || flags == kRotate270;
}

constexpr uint32_t rotate_degrees(uint32_t flags) {
	switch (flags) {
	case kRotate90:  return 90u;
	case kRotate180: return 180u;
	case kRotate270: return 270u;
	default:         return 0u;
	}
}

// Normalize IOFBTransform values across low-nibble (0x3/0x5/0x6) and high-nibble
// kIOScaleRotateFlags (0x30/0x50/0x60) encodings into canonical kRotate0/90/180/270.
constexpr bool normalize_iofb_transform_checked(uint32_t raw, uint32_t *outFlags) {
	if ((raw & ~0x000000ffu) != 0u) return false;
	const uint32_t hi = raw & kRotateFlagsMask;
	const uint32_t lo = (raw & 0x0000000fu) << 4;
	if (hi != 0u && lo != 0u && hi != lo) return false;
	const uint32_t norm = hi | lo;
	if (!rotate_flags_valid(norm)) return false;
	if (outFlags) *outFlags = norm;
	return true;
}

constexpr uint32_t normalize_iofb_transform(uint32_t raw) {
	uint32_t norm = kRotate0;
	return normalize_iofb_transform_checked(raw, &norm) ? norm : kRotate0;
}

// Resolve target transform for setDisplayMode(): installed modes carry authoritative
// scalerFlags, while built-in modes adopt normalized registry IOFBTransform written by
// IOFramebuffer::requestProbe(kIOFBSetTransform) so rotated built-in modes do not drift.
constexpr uint32_t resolve_display_mode_transform(bool targetIsInstalled,
                                                  uint32_t installedRotateFlags,
                                                  bool haveRegTransform,
                                                  uint32_t regTransform,
                                                  uint32_t currentTransform,
                                                  bool rotateAllowed) {
	if (targetIsInstalled) return installedRotateFlags;
	if (haveRegTransform && (rotateAllowed || regTransform == kRotate0)) {
		return regTransform;
	}
	return currentTransform;
}

// Primary HW cursor rotation and DPMS admission policy.
// Rotation stays independent of DPMS blanking: while rotated (activeTransform != 0),
// setCursorImage/setCursorState return kIOReturnUnsupported (RejectUnsupported) so
// WindowServer renders a rotated software/compositor cursor, and DPMS wake / modeset
// reprogram leave HW cursor off until rotated back to 0 degrees.
enum class CursorRequestAction : uint8_t {
	RejectUnsupported = 0u,
	DeferDpmsBlanked  = 1u,
	ProgramHardware   = 2u,
};

constexpr bool cursor_hw_advertised(bool cursorReady, bool stopping, uint32_t activeTransform) {
	return cursorReady && !stopping && activeTransform == kRotate0;
}

constexpr CursorRequestAction eval_cursor_request_action(bool cursorReady,
                                                         bool stopping,
                                                         uint32_t activeTransform,
                                                         bool dpmsSuspended) {
	if (!cursorReady || stopping || activeTransform != kRotate0) {
		return CursorRequestAction::RejectUnsupported;
	}
	if (dpmsSuspended) {
		return CursorRequestAction::DeferDpmsBlanked;
	}
	return CursorRequestAction::ProgramHardware;
}

constexpr bool cursor_hw_restore_allowed(bool cursorReady,
                                         bool stopping,
                                         uint32_t activeTransform,
                                         bool dpmsSuspended) {
	return cursorReady && !stopping && activeTransform == kRotate0 && !dpmsSuspended;
}

// Resolve post-DPMS/S3 cursor visibility when clearing cursor DPMS suspension:
// use saved pre-blank / deferred visibility when suspended, or preserve live visibility otherwise.
constexpr bool cursor_restore_visible_after_dpms(bool wasDpmsSuspended,
                                                 bool curVisible,
                                                 bool dpmsSavedVisible) {
	return wasDpmsSuspended ? dpmsSavedVisible : curVisible;
}

// Scanout rotation admission policy for 4-way display rotation (0/90/180/270 deg).
// DCN 4.01 HUBP forbids 90/270 deg vertical HW rotation on SW_LINEAR surfaces, while macOS
// WindowServer renders rotated desktops into physical-orientation (pipeW x pipeH) IOSurfaces.
// Fails closed to software/compositor transform whenever HW rotation is unsupported for the
// given tiling/format/DML state, with zero hardcoded resolution assumptions.
enum class RotationScanoutMode : uint8_t {
	InvalidFlags = 0u,
	GeometryMismatch,
	CompositorTransform, // surface already matches physical pipeW x pipeH (0 deg HW scanout)
	HwRotation,          // 2D tiled + DML rotated solve + supported format
	FallbackCompositor,  // HW rotation unsupported for tiling/format/DML; fail closed to compositor/SW
};

constexpr RotationScanoutMode evalRotationScanoutAdmission(uint32_t rotateFlags,
                                                           uint32_t swizzleMode,
                                                           bool formatSupported,
                                                           uint32_t surfW,
                                                           uint32_t surfH,
                                                           uint32_t pipeW,
                                                           uint32_t pipeH,
                                                           bool dmlRotatedSolved) {
	if (!rotate_flags_valid(rotateFlags)) return RotationScanoutMode::InvalidFlags;
	if (surfW == 0u || surfH == 0u || pipeW == 0u || pipeH == 0u) {
		return RotationScanoutMode::GeometryMismatch;
	}
	if (!formatSupported) return RotationScanoutMode::FallbackCompositor;
	// Standard macOS WindowServer Metal compositor path: compositor already emits a
	// physical-orientation IOSurface (pipeW x pipeH) for 0/90/180/270 deg rotation.
	if (surfW == pipeW && surfH == pipeH) {
		return RotationScanoutMode::CompositorTransform;
	}
	// Transposed IOSurface (pipeH x pipeW) requesting vertical HW rotation (90/270 deg):
	// DCN 4.01 HUBP requires 2D tiled swizzle (SW_64KB_2D = 3) AND a matching rotated DML solve.
	if (rotate_swaps_axes(rotateFlags) && surfW == pipeH && surfH == pipeW) {
		if (swizzleMode == 0u) return RotationScanoutMode::FallbackCompositor; // SW_LINEAR forbidden
		if (swizzleMode == 3u && dmlRotatedSolved) return RotationScanoutMode::HwRotation;
		return RotationScanoutMode::FallbackCompositor;
	}
	return RotationScanoutMode::GeometryMismatch;
}

// DisplayPipe BAR0 copy row buffer limit (must match rdna4disp::kScratchBytes = 16384).
constexpr uint32_t kDisplayPipeScratchRowBytes = 16384u;
constexpr uint32_t kDisplayPipeMaxScaledWidth  = kDisplayPipeScratchRowBytes / 4u;

struct ScalerInfoSpec {
	uint32_t version;
	uint32_t scalerFeatures;
	uint32_t maxHorizontalPixels;
	uint32_t maxVerticalPixels;
};

constexpr ScalerInfoSpec buildScalerInfoSpec(bool fullBar = true,
                                             uint32_t maxSmallBarW = kDisplayPipeMaxScaledWidth,
                                             uint32_t maxSmallBarH = kScalerMaxVerticalPixels,
                                             bool allowRotate = false) {
	const uint32_t maxW = fullBar ? kScalerMaxHorizontalPixels
	                              : ((maxSmallBarW != 0u && maxSmallBarW < kDisplayPipeMaxScaledWidth)
	                                     ? maxSmallBarW
	                                     : kDisplayPipeMaxScaledWidth);
	const uint32_t fullMaxH = allowRotate ? kScalerMaxRotatedDimension : kScalerMaxVerticalPixels;
	const uint32_t maxH = fullBar ? fullMaxH
	                              : ((maxSmallBarH != 0u && maxSmallBarH < kScalerMaxVerticalPixels)
	                                     ? maxSmallBarH
	                                     : kScalerMaxVerticalPixels);
	const uint32_t feats = kScalerFeatureUpSample | kScalerFeatureDownSample |
	                       (allowRotate ? kScalerFeatureRotate : 0u);
	return ScalerInfoSpec {
		0u,
		feats,
		maxW,
		maxH,
	};
}

constexpr uint32_t probe_options_for_scaler(bool publishScaler, uint32_t scalerFeatures) {
	return (publishScaler && ((scalerFeatures & kScalerFeatureRotate) != 0u))
	           ? kProbeOptionSetTransform
	           : 0u;
}

// Small-BAR (<= 256 MiB BAR0, ReBAR OFF) has limited visible VRAM for scanout slots,
// so scaled HiDPI backing stores may fall back to DisplayPipe BAR0 copies.
// Full-BAR preserves the full 7680x4320 scaler range unchanged; Small-BAR suppresses scaled
// backing stores whose rowbytes exceed 16384 (sw * 4 > 16384) or exceed DisplayPipe copy bounds.
constexpr bool scaledBackingAllowedForBar(bool fullBar,
                                          uint32_t scaledW,
                                          uint32_t scaledH,
                                          uint32_t activeW,
                                          uint32_t activeH,
                                          uint32_t consoleW,
                                          uint32_t consoleH,
                                          uint64_t maxApertureBytes) {
	if (fullBar) return true;
	if (scaledW == 0u || scaledH == 0u) return false;
	const uint64_t rowMin = static_cast<uint64_t>(scaledW) * 4ull;
	if (rowMin > kDisplayPipeScratchRowBytes) return false;
	if (scaledW > activeW || scaledH > activeH) return false;
	if (consoleW != 0u && scaledW > consoleW) return false;
	if (consoleH != 0u && scaledH > consoleH) return false;
	if (maxApertureBytes != 0ull) {
		const uint64_t rowAligned = (rowMin + 255ull) & ~255ull;
		if (rowAligned > UINT32_MAX) return false;
		const uint64_t planeBytes = rowAligned * static_cast<uint64_t>(scaledH);
		if (planeBytes == 0ull || planeBytes > UINT32_MAX || planeBytes > maxApertureBytes) {
			return false;
		}
	}
	return true;
}

// IOGraphicsTypes.h kConnectionColorMode / kConnectionColorModesSupported values.
constexpr uint32_t kColorModeReserved = 0x00000000u;
constexpr uint32_t kColorModeRGB      = 0x00000001u;
constexpr uint32_t kColorModeAuto     = 0x10000000u;

// IOGraphicsTypes.h kConnectionColorDepthsSupported / kConnectionControllerColorDepth bits.
constexpr uint32_t kRgbBpcBits6       = 0x00000001u;
constexpr uint32_t kRgbBpcBits8       = 0x00000002u;
constexpr uint32_t kRgbBpcBits10      = 0x00000004u;
constexpr uint32_t kRgbBpcBits12      = 0x00000008u;

struct TimingColorInfo {
	uint16_t pixelEncoding;
	uint16_t bitsPerColorComponent;
	uint16_t colorimetry;
	uint16_t dynamicRange;
};

struct InstalledMode {
	uint32_t modeId;
	uint32_t appleTimingId;
	rdna4edidmodes::DetailedTiming timing;
	uint32_t horizontalScaled;
	uint32_t verticalScaled;
	uint32_t scalerFlags;
	uint32_t signalConfig;
	uint32_t signalLevels;
	uint64_t minPixelClockHz;
	uint64_t maxPixelClockHz;
	uint32_t numLinks;
	uint32_t verticalBlankingExtension;
	TimingColorInfo color;
	uint16_t dscCompressedBitsPerPixel;
	uint16_t dscSliceHeight;
	uint16_t dscSliceWidth;
	uint16_t vBlankMaxStretch;
	uint16_t vBlankMaxShrink;

	bool isHdr10() const { return (color.dynamicRange & 0x0002u) != 0u; }
	uint32_t rotateFlags() const { return scalerFlags & kRotateFlagsMask; }
	bool isRotated() const { return rotateFlags() != 0u; }
	bool isSwappedAxes() const { return rotate_swaps_axes(rotateFlags()); }
	bool isVrr() const { return verticalBlankingExtension != 0u; }
	uint32_t nominalWidth() const {
		if (horizontalScaled != 0u) return horizontalScaled;
		return isSwappedAxes() ? timing.height : timing.width;
	}
	uint32_t nominalHeight() const {
		if (verticalScaled != 0u) return verticalScaled;
		return isSwappedAxes() ? timing.width : timing.height;
	}
	bool isScaled() const {
		const uint32_t baseW = isSwappedAxes() ? timing.height : timing.width;
		const uint32_t baseH = isSwappedAxes() ? timing.width : timing.height;
		return (horizontalScaled != 0u && horizontalScaled != baseW) ||
		       (verticalScaled != 0u && verticalScaled != baseH);
	}
};

struct ModeTable {
	rdna4edidmodes::ModeList list;
	InstalledMode installed[kMaxInstalledModes];
	size_t installedCount;
	uint32_t activeModeId;
	uint32_t consoleWidth;
	uint32_t consoleHeight;
	uint32_t consoleRowBytes;
	uint16_t imageWidthMm;
	uint16_t imageHeightMm;
	bool fromEdid;
	bool allowBuiltinHdr10;
	bool allowScaledModes;
	uint64_t maxBuiltinHdr10PixelClockHz;
};

struct ModeInfoSummary {
	uint32_t nominalWidth;
	uint32_t nominalHeight;
	uint32_t refreshFixed16_16;
	uint32_t maxDepthIndex;
	uint32_t flags;
	uint16_t imageWidthMm;
	uint16_t imageHeightMm;
};

struct PixelSpec {
	uint32_t bytesPerRow;
	uint32_t bytesPerPlane;
	uint32_t bitsPerPixel;
	uint32_t pixelType;
	uint32_t componentCount;
	uint32_t bitsPerComponent;
	uint32_t componentMasks[3];
	char pixelFormat[64];
	uint32_t activeWidth;
	uint32_t activeHeight;
};

struct TimingSpec {
	uint64_t pixelClockHz;
	uint32_t hActive;
	uint32_t hBlank;
	uint32_t hSyncOffset;
	uint32_t hSyncWidth;
	uint32_t vActive;
	uint32_t vBlank;
	uint32_t vSyncOffset;
	uint32_t vSyncWidth;
	bool hPositive;
	bool vPositive;
};

struct PlaneFormatSpec {
	uint32_t hubpFmt;
	uint32_t cnvcFmt;
	bool is2bit;
};

// IOFramebuffer gamma contract read by IOFramebuffer::start() and CoreDisplay:
// raw 16-bit RGB samples, one entry per DCN PWL knot, no legacy GammaTbl header,
// and a neutral 16.16 per-channel scale until WindowServer programs one.
struct GammaPublication {
	uint32_t dataWidthBits;
	uint32_t entryCount;
	uint32_t headerBytes;
	uint32_t scaleOneQ16;
};

constexpr GammaPublication gammaPublication() {
	return { DCN41_GAMMA_IOFB_WIDTH_BITS, DCN41_GAMMA_IOFB_ENTRY_COUNT,
	         DCN41_GAMMA_IOFB_HEADER_BYTES, DCN41_GAMMA_IOFB_SCALE_ONE_Q16 };
}

// Exact IOGraphicsTypes.h pixel format strings: IO32BitDirectPixels (depth 0) and kIO30BitDirectPixels (depth 1).
inline constexpr char kPixelFmt32[] = "--------RRRRRRRRGGGGGGGGBBBBBBBB";
inline constexpr char kPixelFmt30[] = "--RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB";

inline const char *pixelFormatsList(bool allow30) {
	static constexpr char kOnly32[] = "--------RRRRRRRRGGGGGGGGBBBBBBBB\0";
	static constexpr char kWith30[] =
	    "--------RRRRRRRRGGGGGGGGBBBBBBBB\0--RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB\0";
	return allow30 ? kWith30 : kOnly32;
}

inline uint64_t consolePhysicalAddress(uint64_t baseAddress) {
	return baseAddress & ~3ull;
}

// Boot-arg `garnet-synth-modes` (default ON unless explicitly set to 0):
// when disabled, only explicit EDID/CTA/DisplayID timings are exposed.
constexpr bool synth_modes_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

// Boot-arg `garnet-linkbpc` (default 10; 8 restores 8 bpc kill-switch, 12 opts into 12 bpc).
constexpr uint8_t link_bpc_cap(bool present, uint32_t value) {
	if (!present) return 10u;
	if (value <= 8u) return 8u;
	if (value >= 12u) return 12u;
	return 10u;
}

// Boot-arg `garnet-fb30` (default ON unless explicitly set to 0; strictly gated on EDID >=10 bpc
// + link >=10 bpc via fb30_allowed, paired with DisplayPipe zero-copy ARGB2101010 scanout).
constexpr bool fb30_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

// Minimum BringupStage (ComputeDispatch = 17) required for desktop Metal acceleration.
constexpr uint32_t kDesktopMetalMinStage = 17u;

// Boot-arg and runtime boot-sequencer inputs controlling whether WindowServer desktop
// Metal acceleration is available to back 30-bit FB / scaled HiDPI / kDisplayModeAcceleratorBackedFlag.
struct DesktopMetalGateIn {
	bool     safeMode;
	bool     garnetMetalPresent;
	uint32_t garnetMetalVal;
	bool     garnetAuxPresent;
	uint32_t garnetAuxVal;
	bool     garnetMetalDispPresent;
	uint32_t garnetMetalDispVal;
	bool     garnetMetalWsPresent;
	uint32_t garnetMetalWsVal;
	bool     garnetStagePresent;
	uint32_t garnetStageVal;
	bool     garnetNativePresent;
	uint32_t garnetNativeVal;
	bool     accelUnavailable;
};

// True only when boot-args permit desktop Metal compositing (WindowServer + GarnetAccel
// display pipe + full bringup stage + native VM) and runtime boot sequencing has not
// exited without arming GarnetAccel.
constexpr bool desktop_metal_accel_allowed(const DesktopMetalGateIn &in) {
	if (in.safeMode) return false;
	if (in.garnetMetalPresent && in.garnetMetalVal == 0u) return false;
	if (in.garnetAuxPresent && in.garnetAuxVal == 0u) return false;
	if (in.garnetMetalDispPresent && in.garnetMetalDispVal == 0u) return false;
	if (in.garnetMetalWsPresent && in.garnetMetalWsVal == 0u) return false;
	if (in.garnetStagePresent && in.garnetStageVal < kDesktopMetalMinStage) return false;
	if (in.garnetNativePresent && in.garnetNativeVal == 0u) return false;
	if (in.accelUnavailable) return false;
	return true;
}

// Effective mode/color capability gates for a display head (primary or secondary)
// given boot-arg enables and desktop Metal availability. When desktop Metal is
// unavailable (GPU HUNG, DisplayPipe disarm, safe mode, or non-armed boot),
// 30-bit FB, HDR10, scaled HiDPI modes, and kDisplayModeAcceleratorBackedFlag
// are gated off together.
struct DisplayAccelModeGates {
	bool metalBacked;
	bool allow30Bit;
	bool allowScaledModes;
	bool allowHdr10;
};

constexpr DisplayAccelModeGates effective_display_accel_gates(const DesktopMetalGateIn &gate,
                                                              bool fb30ArgOn,
                                                              bool scalerArgOn,
                                                              bool hdrAdvOn,
                                                              bool hdr10GateOn) {
	const bool metal = desktop_metal_accel_allowed(gate);
	const bool allow30 = metal && fb30ArgOn;
	return DisplayAccelModeGates {
		metal,
		allow30,
		metal && scalerArgOn,
		allow30 && hdrAdvOn && hdr10GateOn,
	};
}

// Boot-arg `garnet-hdradv` (default ON unless explicitly set to 0; strictly gated on CTA-861 HDR10 caps).
constexpr bool hdradv_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

// Boot-arg `garnet-hdr10` (default ON unless explicitly set to 0; strictly gated on CTA-861 HDR10 static metadata).
constexpr bool hdr10_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

// Boot-arg `garnet-scaler` (default ON unless explicitly set to 0; publishes kIOFBScalerInfoKey
// and accepts CoreDisplay scale-resolutions-4k scaled detailed timings when desktop Metal is backed).
constexpr bool scaler_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

// Expose depth index 1 (ARGB2101010) only when gated on and both sink and live/upgradable link carry >=10 bpc.
constexpr bool fb30_allowed(bool gateOn, uint8_t sinkMaxBpc, uint8_t linkBpc) {
	return gateOn && sinkMaxBpc >= 10u && linkBpc >= 10u;
}

// True when modeset can upgrade link bpc from UEFI GOP 8 bpc up to linkBpcCap
// (DisplayPort outputs and HDMI outputs, excluding DVI sinks).
constexpr bool canUpgradeLinkBpc(bool outputFound, bool isDp, bool hdmiCapsValid, bool isHdmi) {
	return outputFound && (isDp || !hdmiCapsValid || isHdmi);
}

// True when a non-DP output is driving DVI-TMDS: prefers recorded modeset transport when
// available, otherwise checks live DIG mode, passive DP++ DVI flag, or non-HDMI EDID.
constexpr bool output_is_dvi_tmds(bool isDp,
                                  bool priorKnown,
                                  bool priorIsDvi,
                                  bool digModeIsDvi,
                                  bool dpDualForceDvi,
                                  bool hdmiCapsValid,
                                  bool hdmiCapsIsHdmi) {
	if (isDp) return false;
	if (priorKnown) return priorIsDvi;
	return digModeIsDvi || dpDualForceDvi || (hdmiCapsValid && !hdmiCapsIsHdmi);
}

// True when FMT spatial dithering operates in RGB space (all DisplayPort outputs and
// non-YCbCr-4:2:0 HDMI/DVI outputs); YCbCr 4:2:0 clears FMT_RGB_RANDOM_ENABLE.
constexpr bool output_is_rgb(bool isDp, bool hdmiY420Active) {
	return isDp || !hdmiY420Active;
}

// On outputs where modeset can upgrade the link from GOP 8 bpc up to linkBpcCap,
// use linkBpcCap so 30-bit depth is advertised before the first 10-bit modeset.
constexpr uint8_t effective30BitLinkBpc(bool canUpgradeLink, uint8_t activeLinkBpc, uint8_t linkBpcCap) {
	if (canUpgradeLink) return linkBpcCap;
	return (activeLinkBpc < linkBpcCap) ? activeLinkBpc : linkBpcCap;
}

// Cap advertised color/timing bpc at 8 when 30-bit FB depth is disabled (e.g., garnet-fb30=0)
// so ' bpc', IOFBTimingRange, and validateDetailedTiming stay strictly consistent.
constexpr uint8_t gatedColorLinkBpcCap(bool allow30, uint8_t linkBpcCap) {
	if (allow30) return linkBpcCap;
	return (linkBpcCap < 8u) ? linkBpcCap : 8u;
}

// Connection color-mode / color-depth attributes (IOGraphicsTypes.h):
// Garnet always drives RGB444; 'cyuv' must report kIODisplayColorModeRGB (0x1), never Reserved (0x0).
constexpr uint32_t connectionColorMode() {
	return kColorModeRGB;
}

constexpr uint32_t connectionColorModesSupported() {
	return kColorModeRGB;
}

constexpr uint32_t connectionColorDepthsSupported(uint8_t sinkMaxBpc, uint8_t effLinkBpc) {
	const uint8_t eff = (sinkMaxBpc < effLinkBpc) ? sinkMaxBpc : effLinkBpc;
	uint32_t mask = kRgbBpcBits8;
	if (eff >= 10u) mask |= kRgbBpcBits10;
	if (eff >= 12u) mask |= kRgbBpcBits12;
	return mask;
}

constexpr uint32_t controllerDepthsSupported(uint8_t linkBpcCap) {
	uint32_t mask = kRgbBpcBits8;
	if (linkBpcCap >= 10u) mask |= kRgbBpcBits10;
	if (linkBpcCap >= 12u) mask |= kRgbBpcBits12;
	return mask;
}

constexpr uint32_t controllerColorDepth(uint8_t activeLinkBpc) {
	if (activeLinkBpc >= 12u) return kRgbBpcBits12;
	if (activeLinkBpc >= 10u) return kRgbBpcBits10;
	return kRgbBpcBits8;
}

constexpr bool connectionColorModeRequestAllowed(uint64_t value) {
	return value == kColorModeRGB || value == kColorModeAuto;
}

constexpr bool connectionColorDepthRequestAllowed(uint64_t value, uint32_t supportedMask) {
	return value != 0ull && value <= 0xFFFFFFFFull &&
	       (static_cast<uint32_t>(value) & ~supportedMask) == 0u;
}

// Exact-size validation for privileged OSData HDR static metadata ("Garnet,HdrMetaV1", 64-byte IOFBHDRMetaDataV1).
enum class HdrMetaPayloadAction : uint8_t {
	Invalid = 0,
	Clear   = 1,
	Apply   = 2,
};

constexpr HdrMetaPayloadAction classifyHdrMetaPayload(bool isData, size_t dataLen, bool isBoolFalse) {
	if (isBoolFalse) return HdrMetaPayloadAction::Clear;
	if (!isData) return HdrMetaPayloadAction::Invalid;
	if (dataLen == 0u) return HdrMetaPayloadAction::Clear;
	if (dataLen == 64u) return HdrMetaPayloadAction::Apply;
	return HdrMetaPayloadAction::Invalid;
}

// True when two physical DetailedTimings describe the exact same wire raster and sync waveform
// (allowing rotation and HiDPI scaled mode-ID switches to skip OTG/link teardown & retraining).
constexpr bool same_physical_timing(const rdna4edidmodes::DetailedTiming &a,
                                    const rdna4edidmodes::DetailedTiming &b) {
	return a.width == b.width &&
	       a.height == b.height &&
	       a.pixelClockHz == b.pixelClockHz &&
	       a.hBlank == b.hBlank &&
	       a.vBlank == b.vBlank &&
	       a.hSyncOffset == b.hSyncOffset &&
	       a.hSyncWidth == b.hSyncWidth &&
	       a.vSyncOffset == b.vSyncOffset &&
	       a.vSyncWidth == b.vSyncWidth &&
	       a.interlaced == b.interlaced &&
	       a.hPositive == b.hPositive &&
	       a.vPositive == b.vPositive;
}

enum class PrimaryModesetKind : uint8_t {
	FullModeset = 0u,
	DepthOnly   = 1u,
	NoHwChange  = 2u,
};

// Classify a primary setDisplayMode() transition:
//  - NoHwChange: identical wire timing, console geometry, depth, link bpc, and VRR mode
//    (including same-timing SDR<->HDR10 switches, 4-way rotation, and HiDPI scaled mode IDs) ->
//    keep DP_VID_STREAM_ENABLE=1 and update wire VSC/HDR-SMD online without stream blanking.
//  - DepthOnly: identical wire timing/geometry/link/VRR with depth change -> lightweight HUBP/CNVC format switch.
//  - FullModeset: timing, geometry, link-bpc upgrade, VRR mode change, or inactive output ->
//    full OTG/link modeset with pre-unblank MSA+SDP.
constexpr PrimaryModesetKind classify_primary_modeset(bool sameTiming,
                                                      bool geomChanged,
                                                      bool depthChanged,
                                                      bool needLinkUpgrade,
                                                      bool vrrModeChanged,
                                                      bool activeOutputFound,
                                                      bool hdrReqChanged = false,
                                                      bool isDp = true) {
	(void)hdrReqChanged;
	(void)isDp;
	if (!sameTiming || geomChanged || needLinkUpgrade || vrrModeChanged || !activeOutputFound) {
		return PrimaryModesetKind::FullModeset;
	}
	return depthChanged ? PrimaryModesetKind::DepthOnly : PrimaryModesetKind::NoHwChange;
}

// Strict CTA-861 HDR10 capability gate: BT.2020 RGB + SMPTE ST.2084 PQ EOTF + Static Metadata Type 1.
constexpr bool ctaHdr10Supported(const rdna4edidmodes::CtaColorCaps &cta) {
	return cta.bt2020rgb && ((cta.eotfMask & 0x04u) != 0u) && ((cta.smdMask & 0x01u) != 0u);
}

// All preconditions required to drive live DP 1.4 / HDMI HDR10 signaling (PQ + BT.2020 + SMD Type 1).
// macOS WindowServer drives 10-bit/FP16 HDR surfaces via native scanout while leaving IOFramebuffer
// depth at either 0 (32-bit SDR surface depth) or 1 (30-bit ARGB2101010 surface depth); wire bpc is
// enforced independently via linkBpc >= 10u.
constexpr bool hdr10_preconditions_met(bool hdr10Gate, const rdna4edidmodes::CtaColorCaps &cta,
                                       uint8_t linkBpc, int32_t depth, bool hdrRequested) {
	return hdr10Gate && ctaHdr10Supported(cta) && linkBpc >= 10u &&
	       (depth == 0 || depth == 1) && hdrRequested;
}

// Classify whether syncHdr10SignalingLocked() must reprogram wire HDR10 packets (VPG/SDP/InfoFrame),
// only reconcile the gamma HDR10 lock, or skip completely to avoid redundant VPG re-uploads.
enum class HdrSyncAction : uint8_t {
	NoOp            = 0u,
	SyncGammaOnly   = 1u,
	ProgramHardware = 2u,
};

constexpr HdrSyncAction classify_hdr10_sync_action(bool want, bool hwActive,
                                                   bool gammaHdrActive,
                                                   bool payloadDirty,
                                                   bool forceReprogram) {
	if (want != hwActive || (want && (payloadDirty || forceReprogram))) {
		return HdrSyncAction::ProgramHardware;
	}
	if (gammaHdrActive != want) {
		return HdrSyncAction::SyncGammaOnly;
	}
	return HdrSyncAction::NoOp;
}

// Pre-depth-switch HDR10 exit only applies when switching to depth=0 while transitioning out of
// HDR10 (!hdrRequested); hdr10_preconditions_met() permits depth=0/1 so calling sync while
// hdrRequested==true would spuriously re-enter HDR10 instead of exiting.
constexpr bool should_exit_hdr10_before_depth_switch(int32_t targetDepth,
                                                     bool hdrActive,
                                                     bool hdrRequested) {
	return targetDepth == 0 && hdrActive && !hdrRequested;
}

// Skip repeated 33 MB WC boot-console clears once already zeroed while DisplayPipe owns scanout;
// always clear on geometry change, first depth transition from boot console, or SW fallback.
constexpr bool should_clear_console_vram(bool geomChanged,
                                         bool consoleClean,
                                         bool displayPipeArmed) {
	return geomChanged || !consoleClean || !displayPipeArmed;
}

inline bool planeFormatForDepth(int32_t depth, PlaneFormatSpec *out) {
	if (!out) return false;
	if (depth == 0) {
		*out = PlaneFormatSpec { 8u, 8u, false };
		return true;
	}
	if (depth == 1) {
		*out = PlaneFormatSpec { 10u, 10u, true };
		return true;
	}
	return false;
}

// 10-bit ARGB2101010 plane (depth 1) is valid on any >= 8-bpc link: DCN 4.1 HUBP/CNVC
// unpacks 10-10-10-2 into the 12-bit internal pipeline and FMT spatially dithers down to
// 8 bpc (SPATIAL8) when the wire link trains at 8 bpc. HDR10 still independently requires >= 10 bpc.
constexpr bool depth_supported_on_link(int32_t depth, uint8_t linkBpc) {
	if (depth == 0) return true;
	if (depth == 1) return linkBpc >= 8u;
	return false;
}

// Allow non-console physical modes on DP or HDMI (TMDS/FRL with DML2.1 + HUBP/DPP resize) unless garnet-same-size=1.
constexpr bool mode_table_same_size_only(bool forceSameSize, bool canDpSwitch, bool canHdmiSwitch) {
	return forceSameSize || (!canDpSwitch && !canHdmiSwitch);
}

// Allow CVT-RB2 refresh-rate step synthesis on both DP and HDMI unless garnet-synth-modes=0.
constexpr bool mode_table_synth_enabled(bool synthBootArgOn, bool canDpSwitch, bool canHdmiSwitch) {
	return synthBootArgOn && (canDpSwitch || canHdmiSwitch);
}

// Primary FB accelerator-unavailable latch state: boot timeout is recoverable when late
// GarnetAccel bind promotes to Ready; runtime GPU hang or DisplayPipe disarm stays latched.
struct AccelLatchState {
	bool unavailable { false };
	bool runtimeDegraded { false };
};

inline bool sync_accel_latch(AccelLatchState *st, bool bootUnavailable,
                             bool runtimeHung, bool runtimeDispDisarm) {
	if (!st) return false;
	const bool prev = st->unavailable;
	if (runtimeHung || runtimeDispDisarm) {
		st->runtimeDegraded = true;
		st->unavailable = true;
	} else if (bootUnavailable) {
		st->unavailable = true;
	} else if (!st->runtimeDegraded) {
		st->unavailable = false;
	}
	return st->unavailable != prev;
}

// IODetailedTimingInformationV2 color fields matching IOGraphicsTypes.h enums.
constexpr TimingColorInfo timingColorInfoForBpc(uint8_t bpc, bool hdrActive = false) {
	const uint16_t bpcMask = (bpc >= 12u) ? 0x0008u
	                       : (bpc >= 10u) ? 0x0004u
	                       : (bpc <= 6u)  ? 0x0001u
	                                      : 0x0002u;
	return TimingColorInfo {
		0x0001u,                                 // kIOPixelEncodingRGB444
		bpcMask,
		hdrActive ? uint16_t(0x0100u) : uint16_t(0x0002u), // kIOColorimetryBT2020 : kIOColorimetrysRGB
		hdrActive ? uint16_t(0x0002u) : uint16_t(0x0001u), // kIODynamicRangeHDR10 : kIODynamicRangeSDR
	};
}

// Built-in driver timing numLinks and wire colorimetry matching CoreDisplay expectations:
// >165 MHz requires numLinks=2; both DP and HDMI emit NativeRGB (0x0001) for built-in
// DisplayID/CVT-RB2 SDR and HDR10 timings so macOS CoreDisplay preserves the monitor's
// native EDID ICC profile instead of forcing kCGColorSpaceITUR_2020/709, while physical
// HDMI wire AVI/DRM BT.2020 + ST.2084 InfoFrames remain driven by modeIsHdr10().
constexpr uint32_t builtinTimingNumLinks(uint64_t pixelClockHz) {
	return (pixelClockHz > 165000000ULL) ? 2u : 1u;
}

constexpr TimingColorInfo builtinTimingColorInfo(uint8_t effBpc, bool isDp, bool hdr10) {
	(void)isDp;
	if (hdr10) {
		return TimingColorInfo {
			0x0001u, // kIOPixelEncodingRGB444
			0x0004u, // kIOBitsPerColorComponent10
			0x0001u, // kIOColorimetryNativeRGB (preserves native EDID ICC on both DP & HDMI)
			0x0002u, // kIODynamicRangeHDR10
		};
	}
	const uint16_t bpcMask = (effBpc >= 12u) ? 0x0008u
	                       : (effBpc >= 10u) ? 0x0004u
	                       : (effBpc <= 6u)  ? 0x0001u
	                                         : 0x0002u;
	return TimingColorInfo {
		0x0001u, // kIOPixelEncodingRGB444
		bpcMask,
		0x0001u, // kIOColorimetryNativeRGB (preserves native EDID ICC on both DP & HDMI)
		0x0001u, // kIODynamicRangeSDR
	};
}

// Gate built-in HDR10 sibling mode IDs strictly on HDR10 caps, 30-bit depth, and >=10 bpc sink/link.
constexpr bool allowBuiltinHdr10ForCaps(bool hdrAdvOn, bool hdr10Gate, bool allow30,
                                        const rdna4edidmodes::CtaColorCaps &cta,
                                        uint8_t sinkMaxBpc, uint8_t linkBpcCap) {
	const uint8_t effBpc = (sinkMaxBpc < linkBpcCap) ? sinkMaxBpc : linkBpcCap;
	return hdrAdvOn && hdr10Gate && allow30 && ctaHdr10Supported(cta) && effBpc >= 10u;
}

// Only emit built-in HDR10 siblings for DisplayID and synthesized CVT-RB2 modes (timings CoreDisplay
// does not install from EDID Block 0/1 CTA into 0x80001xxx).
constexpr bool modeEligibleForBuiltinHdr10(const rdna4edidmodes::DetailedTiming &dt) {
	return dt.source == rdna4edidmodes::SourceDisplayId ||
	       dt.source == rdna4edidmodes::SourceCvtRb2;
}

constexpr bool modeEligibleForBuiltinHdr10(const ModeTable &t,
                                           const rdna4edidmodes::DetailedTiming &dt) {
	return modeEligibleForBuiltinHdr10(dt) &&
	       (t.maxBuiltinHdr10PixelClockHz == 0ull ||
	        dt.pixelClockHz <= t.maxBuiltinHdr10PixelClockHz);
}

constexpr bool isBuiltinHdr10ModeId(uint32_t uid) {
	return (uid & kDetailedTimingModeIdBit) == 0u &&
	       (uid & kBuiltinHdrModeFlag) != 0u &&
	       (uid & ~kBuiltinHdrModeFlag) != 0u;
}

constexpr uint32_t builtinHdr10SiblingId(uint32_t baseModeId) {
	return baseModeId | kBuiltinHdrModeFlag;
}

constexpr uint32_t builtinHdr10BaseId(uint32_t hdrModeId) {
	return hdrModeId & ~kBuiltinHdrModeFlag;
}

// Pure capability masks for IODisplayTimingRangeV2 ("IOFBTimingRange") matching IOGraphicsTypes.h.
struct TimingRangeCaps {
	uint16_t supportedPixelEncoding;
	uint16_t supportedBitsPerColorComponent;
	uint16_t supportedColorimetryModes;
	uint16_t supportedDynamicRangeModes;
	uint64_t maxPixelClockHz;
	uint64_t maxBandwidthBps;
};

// Complete host-testable specification for IODisplayTimingRangeV2 ("IOFBTimingRange").
// Every field checked by CoreDisplay InstallTimingWithOneWireFormat (fbRange_b),
// ValidateTiming (charSizeHorizontalSyncPulse div), CheckTimingWithRange (fbRange_a,
// incl. all 14 charSize* divisors and sync/line-rate bounds), and DSC variant generation.
struct TimingRangeV2Spec {
	uint32_t version;
	uint64_t minPixelClock;
	uint64_t maxPixelClock;
	uint32_t maxPixelError;
	uint32_t supportedSyncFlags;
	uint32_t supportedSignalLevels;
	uint32_t supportedSignalConfigs;
	uint32_t minFrameRate;
	uint32_t maxFrameRate;
	uint32_t minLineRate;
	uint32_t maxLineRate;
	uint32_t maxHorizontalTotal;
	uint32_t maxVerticalTotal;
	uint8_t  charSizeHorizontalActive;
	uint8_t  charSizeHorizontalBlanking;
	uint8_t  charSizeHorizontalSyncOffset;
	uint8_t  charSizeHorizontalSyncPulse;
	uint8_t  charSizeVerticalActive;
	uint8_t  charSizeVerticalBlanking;
	uint8_t  charSizeVerticalSyncOffset;
	uint8_t  charSizeVerticalSyncPulse;
	uint8_t  charSizeHorizontalBorderLeft;
	uint8_t  charSizeHorizontalBorderRight;
	uint8_t  charSizeVerticalBorderTop;
	uint8_t  charSizeVerticalBorderBottom;
	uint8_t  charSizeHorizontalTotal;
	uint8_t  charSizeVerticalTotal;
	uint32_t minHorizontalActiveClocks;
	uint32_t maxHorizontalActiveClocks;
	uint32_t minHorizontalBlankingClocks;
	uint32_t maxHorizontalBlankingClocks;
	uint32_t minHorizontalSyncOffsetClocks;
	uint32_t maxHorizontalSyncOffsetClocks;
	uint32_t minHorizontalPulseWidthClocks;
	uint32_t maxHorizontalPulseWidthClocks;
	uint32_t minVerticalActiveClocks;
	uint32_t maxVerticalActiveClocks;
	uint32_t minVerticalBlankingClocks;
	uint32_t maxVerticalBlankingClocks;
	uint32_t minVerticalSyncOffsetClocks;
	uint32_t maxVerticalSyncOffsetClocks;
	uint32_t minVerticalPulseWidthClocks;
	uint32_t maxVerticalPulseWidthClocks;
	uint32_t minHorizontalBorderLeft;
	uint32_t maxHorizontalBorderLeft;
	uint32_t minHorizontalBorderRight;
	uint32_t maxHorizontalBorderRight;
	uint32_t minVerticalBorderTop;
	uint32_t maxVerticalBorderTop;
	uint32_t minVerticalBorderBottom;
	uint32_t maxVerticalBorderBottom;
	uint32_t maxNumLinks;
	uint32_t minLink0PixelClock;
	uint32_t maxLink0PixelClock;
	uint32_t minLink1PixelClock;
	uint32_t maxLink1PixelClock;
	uint16_t supportedPixelEncoding;
	uint16_t supportedBitsPerColorComponent;
	uint16_t supportedColorimetryModes;
	uint16_t supportedDynamicRangeModes;
	uint64_t maxBandwidth;
	uint32_t dscMinSliceHeight;
	uint32_t dscMaxSliceHeight;
	uint32_t dscMinSliceWidth;
	uint32_t dscMaxSliceWidth;
	uint32_t dscMinSlicePerLine;
	uint32_t dscMaxSlicePerLine;
	uint16_t dscMinBPC;
	uint16_t dscMaxBPC;
	uint16_t dscMinBPP;
	uint16_t dscMaxBPP;
	uint8_t  dscVBR;
	uint8_t  dscBlockPredEnable;
};

constexpr uint16_t kRangeColorimetrySdrBase =
	0x0001u /* kIORangeColorimetryNativeRGB (required by CoreDisplay DP SDR/HDR10) */ |
	0x0002u /* kIORangeColorimetrysRGB */ |
	0x0080u /* kIORangeColorimetryBT709 (required by CoreDisplay HDMI SDR) */;

// Scale IODisplayTimingRangeV2.maxBandwidth to match the DSC-backed pixel-clock ceiling
// when DP DSC is statically validated so CoreDisplay does not prune high-refresh DSC timings
// whose IOFBModes entries carry dscCompressedBitsPerPixel == 0.
inline uint64_t effectiveMaxBandwidthBps(uint64_t rawBwBps, uint64_t maxPixelClockHz,
                                         bool dscEffective, uint8_t sinkMaxBpc,
                                         uint8_t gatedLinkBpcCap) {
	if (!dscEffective || maxPixelClockHz == 0ULL) return rawBwBps;
	const uint8_t rawBpc = (sinkMaxBpc < gatedLinkBpcCap) ? sinkMaxBpc : gatedLinkBpcCap;
	const uint64_t effBpc = (rawBpc >= 12u) ? 12ULL : ((rawBpc >= 10u) ? 10ULL : 8ULL);
	const uint64_t bpp = effBpc * 3ULL;
	const uint64_t dscBwBps = (maxPixelClockHz <= UINT64_MAX / bpp)
	                              ? (maxPixelClockHz * bpp)
	                              : UINT64_MAX;
	return (dscBwBps > rawBwBps) ? dscBwBps : rawBwBps;
}

inline TimingRangeCaps buildTimingRangeCaps(uint8_t sinkMaxBpc, uint8_t linkBpcCap,
                                            const rdna4edidmodes::CtaColorCaps &cta,
                                            uint64_t maxPixelClockHz, uint64_t maxBandwidthBps,
                                            bool allowHdr10 = true) {
	const uint8_t effBpc = (sinkMaxBpc < linkBpcCap) ? sinkMaxBpc : linkBpcCap;
	uint16_t bpcMask = 0x0002u; // kIORangeBitsPerColorComponent8
	if (effBpc >= 10u) bpcMask |= 0x0004u; // kIORangeBitsPerColorComponent10
	if (effBpc >= 12u) bpcMask |= 0x0008u; // kIORangeBitsPerColorComponent12
	uint16_t colorMask = kRangeColorimetrySdrBase;
	if (cta.bt2020rgb) colorMask |= 0x0100u; // kIORangeColorimetryBT2020
	uint16_t dynMask = 0x0001u; // kIORangeDynamicRangeSDR
	if (allowHdr10 && ctaHdr10Supported(cta) && effBpc >= 10u) {
		dynMask |= 0x0002u; // kIORangeDynamicRangeHDR10
	}
	return TimingRangeCaps {
		0x0001u, // kIORangePixelEncodingRGB444
		bpcMask,
		colorMask,
		dynMask,
		maxPixelClockHz,
		maxBandwidthBps,
	};
}

// Non-FRL HDMI / DVI TMDS ceiling for TimingRange & validateDetailedTiming:
// honors EDID HDMI 1.4/2.0 VSDB maxTmdsClockKhz (165 MHz DVI, 300/340 MHz HDMI 1.4, 600 MHz HDMI 2.0)
// and falls back to 600 MHz / 14.4 Gbps when EDID HDMI caps have not been parsed yet.
inline void hdmiNonFrlTimingLimits(bool hdmiCapsValid, uint32_t maxTmdsClockKhz,
                                   uint64_t *outMaxPclkHz, uint64_t *outMaxBwBps) {
	uint64_t pclkHz = 600000000ULL;
	if (hdmiCapsValid && maxTmdsClockKhz > 0u) {
		uint32_t khz = maxTmdsClockKhz;
		if (khz < 165000u) khz = 165000u;
		if (khz > 600000u) khz = 600000u;
		pclkHz = static_cast<uint64_t>(khz) * 1000ULL;
	}
	if (outMaxPclkHz) *outMaxPclkHz = pclkHz;
	if (outMaxBwBps)  *outMaxBwBps  = pclkHz * 24ULL;
}

namespace detail {
template <typename T>
inline auto caps_passive_dp_plus(const T &c, int) -> decltype(c.passiveDpPlus, bool{}) {
	return c.passiveDpPlus;
}
template <typename T>
inline bool caps_passive_dp_plus(const T &, long) { return false; }

template <typename T>
inline auto caps_dp_dual_mode_max_tmds_khz(const T &c, int) -> decltype(c.dpDualModeMaxTmdsKhz, uint32_t{}) {
	return c.dpDualModeMaxTmdsKhz;
}
template <typename T>
inline uint32_t caps_dp_dual_mode_max_tmds_khz(const T &, long) { return 0u; }

template <typename T>
inline auto caps_y420_supported(const T &c, int) -> decltype(c.y420.ycbcr420Supported, bool{}) {
	return c.y420.ycbcr420Supported;
}
template <typename T>
inline bool caps_y420_supported(const T &, long) { return false; }
} // namespace detail

// HDMI 2.1 FRL (+ optional DSC 1.2a) and HDMI TMDS (+ optional YCbCr 4:2:0 / passive DP++)
// TimingRange & mode ceiling helper.
// Generalized across FRL1..FRL6 and arbitrary HF-VSDB / HF-SCDB DSC sink caps.
// Always clamps to DCN DISPCLK / DPPCLK ceilings (accounting for 2:1 ODM when allowDualDsc).
template <typename HdmiCapsT>
inline void hdmiFrlTimingLimits(const HdmiCapsT &caps,
                                uint32_t maxDispClkKhz, uint32_t maxDppClkKhz,
                                bool allowFrl, bool allowDsc, bool allowDualDsc,
                                uint64_t *outMaxPclkHz, uint64_t *outMaxBwBps,
                                bool *outDscCap = nullptr,
                                bool allowY420 = true) {
	uint64_t pclkHz = 600000000ULL;
	uint64_t bwBps = 14400000000ULL;
	bool dscCap = false;
	const bool passiveDp = detail::caps_passive_dp_plus(caps, 0);
	uint32_t effMaxTmdsKhz = caps.maxTmdsClockKhz;
	const uint32_t dpCapKhz = detail::caps_dp_dual_mode_max_tmds_khz(caps, 0);
	if (passiveDp && dpCapKhz > 0u && (effMaxTmdsKhz == 0u || effMaxTmdsKhz > dpCapKhz)) {
		effMaxTmdsKhz = dpCapKhz;
	}
	hdmiNonFrlTimingLimits(caps.valid, effMaxTmdsKhz, &pclkHz, &bwBps);

	// HDMI TMDS YCbCr 4:2:0 doubles admissible pixel clock up to 600 MHz (e.g. 4K@60Hz over
	// 300/340 MHz TMDS), while Type-1 DP++ (165 MHz) stays capped at <= 330 MHz (rejects 4K@60).
	if (allowY420 && caps.valid && caps.isHdmi && detail::caps_y420_supported(caps, 0)) {
		const uint64_t y420PclkHz = (pclkHz <= 300000000ULL) ? (pclkHz * 2ULL) : 600000000ULL;
		if (y420PclkHz > pclkHz) {
			pclkHz = y420PclkHz;
			bwBps = pclkHz * 24ULL;
		}
	}

	const bool effAllowFrl = allowFrl && !passiveDp;
	if (effAllowFrl && caps.valid && caps.isHdmi && (caps.hasHfVsdb || caps.hasHfScdb) &&
	    caps.maxFrlRateCode > 0u) {
		static constexpr uint64_t kFrlEffKbps[6] = {
			7760000ULL,  // 3x3G  (9 Gbps raw)
			15520000ULL, // 3x6G  (18 Gbps raw)
			20693333ULL, // 4x6G  (24 Gbps raw)
			27591111ULL, // 4x8G  (32 Gbps raw)
			34488888ULL, // 4x10G (40 Gbps raw)
			41386666ULL, // 4x12G (48 Gbps raw)
		};
		const uint8_t maxCode = (caps.maxFrlRateCode <= 6u) ? caps.maxFrlRateCode : 6u;
		const uint64_t effKbps = kFrlEffKbps[maxCode - 1u];
		bwBps = effKbps * 1000ULL;
		uint64_t frlMaxHz = (effKbps / 24ULL) * 1000ULL;

		if (allowDsc && caps.dsc12Supported && caps.dscTotalChunkKBytesValid &&
		    caps.dscMaxFrlRateCode >= 1u && caps.dscMaxFrlRateCode <= 6u &&
		    caps.dscMaxSlicesCode >= 1u && caps.dscMaxSlicesCode <= 7u) {
			static constexpr uint8_t  kMaxSlices[7]   = { 1u, 2u, 4u, 8u, 8u, 12u, 16u };
			static constexpr uint32_t kSliceClkKhz[7] = { 340000u, 340000u, 340000u, 340000u,
			                                              400000u, 400000u, 400000u };
			const uint8_t effDscCode = (caps.dscMaxFrlRateCode < maxCode)
			                               ? caps.dscMaxFrlRateCode : maxCode;
			const uint64_t dscEffKbps = kFrlEffKbps[effDscCode - 1u];
			const uint8_t hwSliceCap = allowDualDsc ? 8u : 4u;
			const uint8_t sl = (kMaxSlices[caps.dscMaxSlicesCode - 1u] < hwSliceCap)
			                       ? kMaxSlices[caps.dscMaxSlicesCode - 1u] : hwSliceCap;
			const uint64_t sinkSliceHz = static_cast<uint64_t>(sl) *
			                             static_cast<uint64_t>(kSliceClkKhz[caps.dscMaxSlicesCode - 1u]) * 1000ULL;
			const uint64_t dscLinkHz = (dscEffKbps / 8ULL) * 1000ULL; // 8 bpp minimum DSC target
			const uint64_t dscMaxHz = (sinkSliceHz < dscLinkHz) ? sinkSliceHz : dscLinkHz;
			if (dscMaxHz > frlMaxHz) frlMaxHz = dscMaxHz;
			dscCap = true;
		}

		const uint64_t pipeScale = (dscCap && allowDualDsc) ? 2ULL : 1ULL;
		if (maxDispClkKhz > 0u) {
			const uint64_t d = (static_cast<uint64_t>(maxDispClkKhz) * 1000ULL * 100ULL * pipeScale) / 105ULL;
			if (d < frlMaxHz) frlMaxHz = d;
		}
		if (maxDppClkKhz > 0u) {
			const uint64_t d = (static_cast<uint64_t>(maxDppClkKhz) * 1000ULL * 100ULL * pipeScale) / 103ULL;
			if (d < frlMaxHz) frlMaxHz = d;
		}
		if (frlMaxHz > pclkHz) pclkHz = frlMaxHz;
	}

	if (outMaxPclkHz) *outMaxPclkHz = pclkHz;
	if (outMaxBwBps)  *outMaxBwBps  = bwBps;
	if (outDscCap)    *outDscCap    = dscCap;
}

inline TimingRangeV2Spec buildTimingRangeV2Spec(const TimingRangeCaps &caps,
                                                const rdna4edidmodes::Limits &limits,
                                                bool dscSupported,
                                                uint8_t sinkMaxBpc,
                                                uint8_t gatedLinkBpcCap,
                                                uint32_t dscMaxSliceWidthPx,
                                                bool dscBlockPredEnable,
                                                bool vrrSupported = false,
                                                uint8_t dscMaxSlicesPerLine = 4u) {
	TimingRangeV2Spec s {};
	const uint64_t minPclk = 25000000ULL;
	const uint64_t maxPclk = (caps.maxPixelClockHz >= minPclk) ? caps.maxPixelClockHz : minPclk;
	uint32_t maxHz = 480u;
	if (limits.valid) {
		maxHz = 240u;
		if (limits.maxRefreshMilliHz > 238000u) {
			const uint32_t edidMax = limits.maxRefreshMilliHz / 1000u + 2u;
			maxHz = (edidMax > 480u) ? 480u : edidMax;
		}
	}

	s.version                       = 2u; // kIOTimingRangeV2
	s.minPixelClock                 = minPclk;
	s.maxPixelClock                 = maxPclk;
	s.maxPixelError                 = 0u;
	s.supportedSyncFlags            = kRangeSupportsSeparateSyncs |
	                                  (vrrSupported ? kRangeSupportsVariableRefreshRate : 0u);
	s.supportedSignalLevels         = 0x00000001u; // kIORangeSupportsSignal_0700_0300
	s.supportedSignalConfigs        = 0u;          // progressive only (no interlaced, no MAT)
	s.minFrameRate                  = 20u;         // DCN 4.01 GPU floor (allows 24/30Hz CTA & 47.95Hz floor div)
	s.maxFrameRate                  = maxHz;
	s.minLineRate                   = 10000u;      // 10 kHz (covers 480p@24Hz = 12.6 kHz, 640x480@60 = 31.5 kHz)
	s.maxLineRate                   = 1000000u;    // 1 MHz  (covers 4K@160Hz = 352 kHz, 4K@240Hz/8K@120Hz = 540 kHz)
	s.maxHorizontalTotal            = 16384u;
	s.maxVerticalTotal              = 8192u;
	// All 14 charSize* divisors MUST be non-zero (CoreDisplay executes x86 `div` on every byte without zero checks).
	s.charSizeHorizontalActive      = 1u;
	s.charSizeHorizontalBlanking    = 1u;
	s.charSizeHorizontalSyncOffset  = 1u;
	s.charSizeHorizontalSyncPulse   = 1u;
	s.charSizeVerticalActive        = 1u;
	s.charSizeVerticalBlanking      = 1u;
	s.charSizeVerticalSyncOffset    = 1u;
	s.charSizeVerticalSyncPulse     = 1u;
	s.charSizeHorizontalBorderLeft  = 1u;
	s.charSizeHorizontalBorderRight = 1u;
	s.charSizeVerticalBorderTop     = 1u;
	s.charSizeVerticalBorderBottom  = 1u;
	s.charSizeHorizontalTotal       = 1u;
	s.charSizeVerticalTotal         = 1u;
	s.minHorizontalActiveClocks     = 320u;
	s.maxHorizontalActiveClocks     = 7680u;
	s.minHorizontalBlankingClocks   = 16u;
	s.maxHorizontalBlankingClocks   = 4096u;
	s.minHorizontalSyncOffsetClocks = 0u;
	s.maxHorizontalSyncOffsetClocks = 4096u;
	s.minHorizontalPulseWidthClocks = 1u;
	s.maxHorizontalPulseWidthClocks = 4096u;
	s.minVerticalActiveClocks       = 200u;
	s.maxVerticalActiveClocks       = 4320u;
	s.minVerticalBlankingClocks     = 4u;
	s.maxVerticalBlankingClocks     = 2048u;
	s.minVerticalSyncOffsetClocks   = 0u;
	s.maxVerticalSyncOffsetClocks   = 2048u;
	s.minVerticalPulseWidthClocks   = 1u;
	s.maxVerticalPulseWidthClocks   = 2048u;
	s.minHorizontalBorderLeft       = 0u;
	s.maxHorizontalBorderLeft       = 0u;
	s.minHorizontalBorderRight      = 0u;
	s.maxHorizontalBorderRight      = 0u;
	s.minVerticalBorderTop          = 0u;
	s.maxVerticalBorderTop          = 0u;
	s.minVerticalBorderBottom       = 0u;
	s.maxVerticalBorderBottom       = 0u;
	// CoreDisplay InstallTimingImpl assigns numLinks=2 to every digital timing >165 MHz (DP) or
	// >HDMI VSDB max_tmds_clock, and CheckTimingWithRange rejects numLinks > maxNumLinks with 0x23
	// -> ValidateTiming 0xe00002e2 ("fbRange_a"). Advertise 2 links whenever maxPclk > 165 MHz.
	s.maxNumLinks                   = (maxPclk > 165000000ULL) ? 2u : 1u;
	s.minLink0PixelClock            = static_cast<uint32_t>(minPclk / 1000ULL);
	const uint64_t maxLink0Khz      = maxPclk / 1000ULL;
	s.maxLink0PixelClock            = (maxLink0Khz > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(maxLink0Khz);
	s.minLink1PixelClock            = (s.maxNumLinks >= 2u) ? s.minLink0PixelClock : 0u;
	s.maxLink1PixelClock            = (s.maxNumLinks >= 2u) ? s.maxLink0PixelClock : 0u;
	s.supportedPixelEncoding         = caps.supportedPixelEncoding;
	s.supportedBitsPerColorComponent = caps.supportedBitsPerColorComponent;
	s.supportedColorimetryModes      = caps.supportedColorimetryModes;
	s.supportedDynamicRangeModes     = caps.supportedDynamicRangeModes;
	s.maxBandwidth                   = caps.maxBandwidthBps;

	if (dscSupported) {
		const uint8_t effBpc = (sinkMaxBpc < gatedLinkBpcCap) ? sinkMaxBpc : gatedLinkBpcCap;
		const uint8_t maxSl = (dscMaxSlicesPerLine >= 1u && dscMaxSlicesPerLine <= 8u)
		                          ? dscMaxSlicesPerLine
		                          : 4u;
		s.dscMinSliceHeight   = 8u;
		s.dscMaxSliceHeight   = 120u;
		s.dscMinSliceWidth    = 320u;
		s.dscMaxSliceWidth    = (dscMaxSliceWidthPx >= 320u) ? dscMaxSliceWidthPx : 2560u;
		s.dscMinSlicePerLine  = 1u;
		s.dscMaxSlicePerLine  = maxSl;
		s.dscMinBPC           = 8u;
		s.dscMaxBPC           = (effBpc >= 8u) ? effBpc : 8u;
		s.dscMinBPP           = 8u;
		s.dscMaxBPP           = 15u;
		s.dscVBR              = 0u;
		s.dscBlockPredEnable  = dscBlockPredEnable ? 1u : 0u;
	}
	return s;
}

// Host-testable representation of an IODetailedTimingInformationV2 candidate passed to
// validateDetailedTiming() / setDetailedTimings() (modeId lives in __reservedA[0]).
struct DetailedTimingCandidate {
	uint32_t modeId;
	uint32_t appleTimingId;
	uint32_t horizontalScaledInset;
	uint32_t verticalScaledInset;
	uint32_t scalerFlags;
	uint32_t horizontalScaled;
	uint32_t verticalScaled;
	uint32_t signalConfig;
	uint32_t signalLevels;
	uint64_t pixelClockHz;
	uint64_t minPixelClockHz;
	uint64_t maxPixelClockHz;
	uint32_t hActive;
	uint32_t hBlank;
	uint32_t hSyncOffset;
	uint32_t hSyncWidth;
	uint32_t vActive;
	uint32_t vBlank;
	uint32_t vSyncOffset;
	uint32_t vSyncWidth;
	uint32_t hSyncConfig;
	uint32_t vSyncConfig;
	uint32_t numLinks;
	uint32_t verticalBlankingExtension;
	uint16_t pixelEncoding;
	uint16_t bitsPerColorComponent;
	uint16_t colorimetry;
	uint16_t dynamicRange;
	uint16_t dscCompressedBitsPerPixel;
	uint16_t dscSliceHeight;
	uint16_t dscSliceWidth;
	uint16_t vBlankMaxStretch;
	uint16_t vBlankMaxShrink;
};

struct DetailedTimingValidationCaps {
	uint64_t maxPixelClockHz;
	uint64_t maxApertureBytes;
	uint32_t consoleWidth;
	uint32_t consoleHeight;
	uint32_t consoleRowBytes;
	rdna4edidmodes::Limits limits;
	uint16_t supportedPixelEncoding;
	uint16_t supportedBpc;
	uint16_t supportedColorimetry;
	uint16_t supportedDynamicRange;
	bool allow30Bit;
	bool dscSupported;
	bool allowScaledModes;
	bool smallBar;
	bool allowRotate { false };
	bool allowVrr { false };
	uint64_t maxNonDscBandwidthBps { 0ull };
};

inline bool validateDetailedTimingCandidate(const DetailedTimingCandidate &in,
                                            const DetailedTimingValidationCaps &caps,
                                            InstalledMode *out) {
	// Always reject interlaced or inset modes, and unknown scalerFlags bits.
	if ((in.signalConfig & 0x00000004u) != 0u) return false;
	if (in.horizontalScaledInset != 0u || in.verticalScaledInset != 0u) return false;
	if ((in.scalerFlags & ~(kRotateFlagsMask | 0x00000001u)) != 0u) return false;

	const uint32_t rotFlags = in.scalerFlags & kRotateFlagsMask;
	if (rotFlags != 0u) {
		if (!caps.allowRotate || !rotate_flags_valid(rotFlags)) return false;
	}
	const bool swapsAxes = rotate_swaps_axes(rotFlags);
	const uint32_t baseW = swapsAxes ? in.vActive : in.hActive;
	const uint32_t baseH = swapsAxes ? in.hActive : in.vActive;
	const uint32_t maxScaledH = swapsAxes ? kScalerMaxRotatedDimension : kScalerMaxVerticalPixels;

	const bool hasHScale = (in.horizontalScaled != 0u && in.horizontalScaled != baseW);
	const bool hasVScale = (in.verticalScaled != 0u && in.verticalScaled != baseH);
	if (hasHScale || hasVScale) {
		if (!caps.allowScaledModes) return false;
		if (in.horizontalScaled == 0u || in.verticalScaled == 0u) return false;
		if (in.horizontalScaled < 200u || in.horizontalScaled > kScalerMaxHorizontalPixels ||
		    in.verticalScaled < 200u || in.verticalScaled > maxScaledH) {
			return false;
		}
		if (!scaledBackingAllowedForBar(!caps.smallBar,
		                                in.horizontalScaled, in.verticalScaled,
		                                baseW, baseH,
		                                swapsAxes ? caps.consoleHeight : caps.consoleWidth,
		                                swapsAxes ? caps.consoleWidth : caps.consoleHeight,
		                                caps.maxApertureBytes)) {
			return false;
		}
	} else {
		if ((in.horizontalScaled != 0u) != (in.verticalScaled != 0u)) return false;
		if ((in.scalerFlags & 0x00000001u) != 0u &&
		    !(in.horizontalScaled != 0u && caps.allowScaledModes)) {
			return false;
		}
	}

	if (in.verticalBlankingExtension != 0u) {
		if (!caps.allowVrr) return false;
		const uint64_t extVTotal = static_cast<uint64_t>(in.vActive) +
		                           static_cast<uint64_t>(in.vBlank) +
		                           static_cast<uint64_t>(in.verticalBlankingExtension);
		if (extVTotal > 32768ull) return false; // DCN 4.01 15-bit OTG_V_TOTAL_MAX ceiling
	}

	if (in.hActive < 320u || in.hActive > rdna4edidmodes::MaxModeWidth ||
	    in.vActive < 200u || in.vActive > rdna4edidmodes::MaxModeHeight) {
		return false;
	}
	if (in.hBlank == 0u || in.vBlank == 0u || in.hSyncWidth == 0u || in.vSyncWidth == 0u) {
		return false;
	}
	if (static_cast<uint64_t>(in.hSyncOffset) + static_cast<uint64_t>(in.hSyncWidth) > in.hBlank ||
	    static_cast<uint64_t>(in.vSyncOffset) + static_cast<uint64_t>(in.vSyncWidth) > in.vBlank) {
		return false;
	}

	const uint64_t clkCap = (caps.maxPixelClockHz > 0ull && caps.maxPixelClockHz <= rdna4edidmodes::MaxPixelClockHz)
	                            ? caps.maxPixelClockHz
	                            : rdna4edidmodes::MaxPixelClockHz;
	if (in.pixelClockHz < 25000000ull || in.pixelClockHz > clkCap) return false;

	// Ensure linear framebuffer surface fits inside the reserved VRAM aperture.
	const uint64_t minRow = static_cast<uint64_t>(in.hActive) * 4ull;
	const uint64_t rowBytes = (in.hActive == caps.consoleWidth && in.vActive == caps.consoleHeight &&
	                           caps.consoleRowBytes >= minRow)
	                              ? static_cast<uint64_t>(caps.consoleRowBytes)
	                              : ((minRow + 255ull) & ~255ull);
	if (rowBytes == 0ull || rowBytes > UINT32_MAX) return false;
	const uint64_t planeBytes = rowBytes * static_cast<uint64_t>(in.vActive);
	if (planeBytes == 0ull || planeBytes > UINT32_MAX) return false;
	if (caps.maxApertureBytes > 0ull && planeBytes > caps.maxApertureBytes) return false;

	rdna4edidmodes::DetailedTiming dt {};
	dt.pixelClockHz = in.pixelClockHz;
	dt.width        = in.hActive;
	dt.height       = in.vActive;
	dt.hBlank       = in.hBlank;
	dt.hSyncOffset  = in.hSyncOffset;
	dt.hSyncWidth   = in.hSyncWidth;
	dt.vBlank       = in.vBlank;
	dt.vSyncOffset  = in.vSyncOffset;
	dt.vSyncWidth   = in.vSyncWidth;
	dt.hPositive    = (in.hSyncConfig & 1u) != 0u;
	dt.vPositive    = (in.vSyncConfig & 1u) != 0u;
	dt.interlaced   = false;
	dt.preferred    = false;
	dt.source       = rdna4edidmodes::SourceEdid;

	const uint32_t refreshMHz = dt.refreshMilliHz();
	uint32_t maxRefreshMHz = 481000u;
	if (caps.limits.valid) {
		maxRefreshMHz = (caps.limits.maxRefreshMilliHz > 240000u)
		                    ? ((caps.limits.maxRefreshMilliHz + 1000u <= 481000u)
		                           ? (caps.limits.maxRefreshMilliHz + 1000u)
		                           : 481000u)
		                    : 241000u;
	}
	if (refreshMHz < 20000u || refreshMHz > maxRefreshMHz) return false;

	// Validate pixel encoding: RGB444 (0x0001) or unspecified (0).
	const uint16_t enc = (in.pixelEncoding == 0u) ? 0x0001u : in.pixelEncoding;
	if (enc != 0x0001u || (caps.supportedPixelEncoding & enc) == 0u) return false;

	// Validate dynamic range: SDR (0 / 0x0001) or HDR10 (0x0002, strictly gated).
	const uint16_t dyn = (in.dynamicRange == 0u) ? 0x0001u : in.dynamicRange;
	const bool isHdr10 = (dyn == 0x0002u);
	if (dyn != 0x0001u && !isHdr10) return false;
	if (isHdr10 && ((caps.supportedDynamicRange & 0x0002u) == 0u || !caps.allow30Bit)) {
		return false;
	}

	// Validate bits per color component: single supported bit, >= 10 bpc required for HDR10.
	uint16_t bpc = in.bitsPerColorComponent;
	if (bpc == 0u) {
		bpc = isHdr10 ? 0x0004u : 0x0002u;
	} else {
		if ((bpc & (bpc - 1u)) != 0u) return false;
		if ((bpc & ~(0x0002u | 0x0004u | 0x0008u)) != 0u) return false;
	}
	if ((caps.supportedBpc & bpc) == 0u) return false;
	if (isHdr10 && bpc < 0x0004u) return false;
	if (!caps.dscSupported && caps.maxNonDscBandwidthBps > 0ull && isHdr10) {
		const uint64_t bpp = (bpc >= 0x0008u) ? 36ull : 30ull;
		if (in.pixelClockHz > caps.maxNonDscBandwidthBps / bpp) return false;
	}

	// Validate colorimetry: single bit supported by sink/range.
	// CoreDisplay uses NativeRGB (0x0001) for DP SDR/HDR10 and BT709 (0x0080) / BT2020 (0x0100) for HDMI SDR/HDR10.
	uint16_t col = in.colorimetry;
	if (col == 0u) {
		col = isHdr10 ? 0x0100u : 0x0001u;
	} else if ((col & (col - 1u)) != 0u) {
		return false;
	}
	if (isHdr10) {
		if ((col != 0x0001u && col != 0x0100u) ||
		    (caps.supportedColorimetry & col) == 0u ||
		    (caps.supportedColorimetry & 0x0100u) == 0u) {
			return false;
		}
	} else {
		if ((col & ~(0x0001u | 0x0002u | 0x0004u | 0x0040u | 0x0080u | 0x0100u)) != 0u ||
		    (caps.supportedColorimetry & col) == 0u) {
			return false;
		}
	}

	if (in.dscCompressedBitsPerPixel != 0u && !caps.dscSupported) return false;

	if (out) {
		*out = InstalledMode {};
		out->modeId                    = in.modeId;
		out->appleTimingId             = in.appleTimingId;
		out->timing                    = dt;
		out->horizontalScaled          = in.horizontalScaled;
		out->verticalScaled            = in.verticalScaled;
		out->scalerFlags               = in.scalerFlags;
		out->signalConfig              = in.signalConfig;
		out->signalLevels              = in.signalLevels;
		out->minPixelClockHz           = in.minPixelClockHz ? in.minPixelClockHz : in.pixelClockHz;
		out->maxPixelClockHz           = in.maxPixelClockHz ? in.maxPixelClockHz : in.pixelClockHz;
		out->numLinks                  = in.numLinks ? in.numLinks : 1u;
		out->verticalBlankingExtension = in.verticalBlankingExtension;
		out->color                     = TimingColorInfo { enc, bpc, col, dyn };
		out->dscCompressedBitsPerPixel = in.dscCompressedBitsPerPixel;
		out->dscSliceHeight            = in.dscSliceHeight;
		out->dscSliceWidth             = in.dscSliceWidth;
		out->vBlankMaxStretch          = in.vBlankMaxStretch;
		out->vBlankMaxShrink           = in.vBlankMaxShrink;
	}
	return true;
}

// ---- Behavior-neutral telemetry rings (exported read-only as Garnet,FbAttrSeen / Garnet,AgdcSeen) ----
struct FbAttrRecord {
	uint8_t op;       // 'G'=getAttr, 'S'=setAttr, 'g'=getConnAttr, 's'=setConnAttr
	uint32_t selector;
	uint32_t count;
	uint64_t lastValue;
};

struct FbTimingColorRecord {
	uint8_t op; // 'V'=validateDetailedTiming, 'D'=setDetailedTimings
	uint16_t pixelEncoding;
	uint16_t bpc;
	uint16_t colorimetry;
	uint16_t dynamicRange;
	uint32_t width;
	uint32_t height;
	uint32_t pclkKhz;
	uint32_t count;
};

struct FbGammaRecord {
	uint32_t calls;
	uint32_t channelCount;
	uint32_t dataCount;
	uint32_t dataWidth;
	uint32_t firstSample;
	uint32_t lastSample;
	bool syncToVbl;
};

struct FbTelemetryState {
	static constexpr size_t kMaxAttrs = 32u;
	static constexpr size_t kMaxTimings = 8u;
	FbAttrRecord attrs[kMaxAttrs];
	size_t attrCount;
	size_t attrNext;
	uint32_t hdrmCount;
	bool hdrmValid;
	FbTimingColorRecord timings[kMaxTimings];
	size_t timingCount;
	size_t timingNext;
	FbGammaRecord gamma;
};

inline void fbTelemetryRecordAttr(FbTelemetryState &s, uint8_t op, uint32_t selector, uint64_t value) {
	for (size_t i = 0u; i < s.attrCount; ++i) {
		if (s.attrs[i].op == op && s.attrs[i].selector == selector) {
			++s.attrs[i].count;
			s.attrs[i].lastValue = value;
			return;
		}
	}
	const size_t idx = (s.attrCount < FbTelemetryState::kMaxAttrs) ? s.attrCount++ : s.attrNext;
	s.attrs[idx] = FbAttrRecord { op, selector, 1u, value };
	s.attrNext = (idx + 1u) % FbTelemetryState::kMaxAttrs;
}

inline void fbTelemetryRecordHdrm(FbTelemetryState &s, bool validatedV1) {
	++s.hdrmCount;
	if (validatedV1) s.hdrmValid = true;
}

inline void fbTelemetryRecordTiming(FbTelemetryState &s, uint8_t op, uint32_t w, uint32_t h,
                                    uint32_t pclkKhz, uint16_t enc, uint16_t bpc,
                                    uint16_t colorim, uint16_t dynRange) {
	for (size_t i = 0u; i < s.timingCount; ++i) {
		auto &r = s.timings[i];
		if (r.op == op && r.width == w && r.height == h && r.pixelEncoding == enc &&
		    r.bpc == bpc && r.colorimetry == colorim && r.dynamicRange == dynRange) {
			++r.count;
			r.pclkKhz = pclkKhz;
			return;
		}
	}
	const size_t idx = (s.timingCount < FbTelemetryState::kMaxTimings) ? s.timingCount++ : s.timingNext;
	s.timings[idx] = FbTimingColorRecord { op, enc, bpc, colorim, dynRange, w, h, pclkKhz, 1u };
	s.timingNext = (idx + 1u) % FbTelemetryState::kMaxTimings;
}

inline void fbTelemetryRecordGamma(FbTelemetryState &s, uint32_t channels, uint32_t count,
                                   uint32_t width, bool syncToVbl, uint32_t firstSample,
                                   uint32_t lastSample) {
	++s.gamma.calls;
	s.gamma.channelCount = channels;
	s.gamma.dataCount = count;
	s.gamma.dataWidth = width;
	s.gamma.syncToVbl = syncToVbl;
	s.gamma.firstSample = firstSample;
	s.gamma.lastSample = lastSample;
}

struct AgdcUnknownRecord {
	uint32_t cmd;
	uint32_t count;
	uint32_t inSize;
	uint32_t outSize;
	uint8_t inHead[16];
	uint8_t inHeadLen;
};

struct AgdcUnknownRing {
	static constexpr size_t kMaxEntries = 16u;
	AgdcUnknownRecord entries[kMaxEntries];
	size_t count;
	size_t next;
};

inline void agdcRecordUnknown(AgdcUnknownRing &r, uint32_t cmd, uint32_t inSize, uint32_t outSize,
                              const uint8_t *inBytes, size_t inAvail) {
	const size_t copyLen = (inBytes && inAvail > 0u) ? ((inAvail < 16u) ? inAvail : 16u) : 0u;
	for (size_t i = 0u; i < r.count; ++i) {
		if (r.entries[i].cmd == cmd) {
			++r.entries[i].count;
			r.entries[i].inSize = inSize;
			r.entries[i].outSize = outSize;
			r.entries[i].inHeadLen = static_cast<uint8_t>(copyLen);
			if (copyLen) memcpy(r.entries[i].inHead, inBytes, copyLen);
			return;
		}
	}
	const size_t idx = (r.count < AgdcUnknownRing::kMaxEntries) ? r.count++ : r.next;
	AgdcUnknownRecord rec {};
	rec.cmd = cmd;
	rec.count = 1u;
	rec.inSize = inSize;
	rec.outSize = outSize;
	rec.inHeadLen = static_cast<uint8_t>(copyLen);
	if (copyLen) memcpy(rec.inHead, inBytes, copyLen);
	r.entries[idx] = rec;
	r.next = (idx + 1u) % AgdcUnknownRing::kMaxEntries;
}

namespace detail {
inline void appendChar(char *buf, size_t cap, size_t &pos, char c) {
	if (pos + 1u < cap) buf[pos++] = c;
}
inline void appendStr(char *buf, size_t cap, size_t &pos, const char *s) {
	while (s && *s && pos + 1u < cap) buf[pos++] = *s++;
}
inline void appendHex(char *buf, size_t cap, size_t &pos, uint64_t v, unsigned digits) {
	static constexpr char kHex[] = "0123456789abcdef";
	for (unsigned i = digits; i > 0u; --i) {
		appendChar(buf, cap, pos, kHex[(v >> ((i - 1u) * 4u)) & 0xfu]);
	}
}
inline void appendDec(char *buf, size_t cap, size_t &pos, uint64_t v) {
	char tmp[24];
	size_t n = 0u;
	do {
		tmp[n++] = static_cast<char>('0' + (v % 10u));
		v /= 10u;
	} while (v > 0u && n < sizeof(tmp));
	while (n > 0u) appendChar(buf, cap, pos, tmp[--n]);
}
inline void append4cc(char *buf, size_t cap, size_t &pos, uint32_t sel) {
	bool printable = true;
	char cc[4];
	for (int i = 0; i < 4; ++i) {
		const unsigned char c = static_cast<unsigned char>((sel >> (24 - i * 8)) & 0xffu);
		if (c < 0x20u || c > 0x7eu) printable = false;
		cc[i] = static_cast<char>(c);
	}
	if (printable) {
		appendChar(buf, cap, pos, '\'');
		for (int i = 0; i < 4; ++i) appendChar(buf, cap, pos, cc[i]);
		appendChar(buf, cap, pos, '\'');
	} else {
		appendStr(buf, cap, pos, "0x");
		appendHex(buf, cap, pos, sel, 8u);
	}
}
} // namespace detail

inline size_t formatFbAttrSeen(const FbTelemetryState &s, char *buf, size_t cap) {
	if (!buf || cap == 0u) return 0u;
	size_t pos = 0u;
	detail::appendStr(buf, cap, pos, "attrs=");
	for (size_t i = 0u; i < s.attrCount; ++i) {
		if (i > 0u) detail::appendChar(buf, cap, pos, ',');
		detail::appendChar(buf, cap, pos, static_cast<char>(s.attrs[i].op));
		detail::appendChar(buf, cap, pos, ':');
		detail::append4cc(buf, cap, pos, s.attrs[i].selector);
		detail::appendChar(buf, cap, pos, 'x');
		detail::appendDec(buf, cap, pos, s.attrs[i].count);
	}
	if (s.timingCount > 0u) {
		detail::appendStr(buf, cap, pos, " timings=");
		for (size_t i = 0u; i < s.timingCount; ++i) {
			if (i > 0u) detail::appendChar(buf, cap, pos, ',');
			const auto &t = s.timings[i];
			detail::appendChar(buf, cap, pos, static_cast<char>(t.op));
			detail::appendChar(buf, cap, pos, ':');
			detail::appendDec(buf, cap, pos, t.width);
			detail::appendChar(buf, cap, pos, 'x');
			detail::appendDec(buf, cap, pos, t.height);
			detail::appendStr(buf, cap, pos, "/e");
			detail::appendHex(buf, cap, pos, t.pixelEncoding, 2u);
			detail::appendStr(buf, cap, pos, "b");
			detail::appendHex(buf, cap, pos, t.bpc, 2u);
			detail::appendStr(buf, cap, pos, "c");
			detail::appendHex(buf, cap, pos, t.colorimetry, 4u);
			detail::appendStr(buf, cap, pos, "d");
			detail::appendHex(buf, cap, pos, t.dynamicRange, 2u);
		}
	}
	if (s.gamma.calls > 0u) {
		detail::appendStr(buf, cap, pos, " gamma=");
		detail::appendDec(buf, cap, pos, s.gamma.calls);
		detail::appendChar(buf, cap, pos, ':');
		detail::appendDec(buf, cap, pos, s.gamma.channelCount);
		detail::appendChar(buf, cap, pos, 'x');
		detail::appendDec(buf, cap, pos, s.gamma.dataCount);
		detail::appendChar(buf, cap, pos, 'x');
		detail::appendDec(buf, cap, pos, s.gamma.dataWidth);
		detail::appendStr(buf, cap, pos, "[");
		detail::appendHex(buf, cap, pos, s.gamma.firstSample, 4u);
		detail::appendStr(buf, cap, pos, "..");
		detail::appendHex(buf, cap, pos, s.gamma.lastSample, 4u);
		detail::appendChar(buf, cap, pos, ']');
	}
	if (s.hdrmCount > 0u) {
		detail::appendStr(buf, cap, pos, " hdrm=");
		detail::appendDec(buf, cap, pos, s.hdrmCount);
		if (s.hdrmValid) {
			detail::appendStr(buf, cap, pos, ":v1");
		}
	}
	buf[pos] = '\0';
	return pos;
}

inline size_t formatAgdcSeen(const AgdcUnknownRing &r, char *buf, size_t cap) {
	if (!buf || cap == 0u) return 0u;
	size_t pos = 0u;
	for (size_t i = 0u; i < r.count; ++i) {
		if (i > 0u) detail::appendChar(buf, cap, pos, ';');
		const auto &e = r.entries[i];
		detail::appendStr(buf, cap, pos, "0x");
		detail::appendHex(buf, cap, pos, e.cmd, 4u);
		detail::appendChar(buf, cap, pos, 'x');
		detail::appendDec(buf, cap, pos, e.count);
		detail::appendStr(buf, cap, pos, " in=");
		detail::appendDec(buf, cap, pos, e.inSize);
		detail::appendStr(buf, cap, pos, " out=");
		detail::appendDec(buf, cap, pos, e.outSize);
		if (e.inHeadLen > 0u) {
			detail::appendStr(buf, cap, pos, " head=");
			for (uint8_t j = 0u; j < e.inHeadLen; ++j) detail::appendHex(buf, cap, pos, e.inHead[j], 2u);
		}
	}
	buf[pos] = '\0';
	return pos;
}

inline bool validateApertureRange(uint64_t bar0Phys, uint64_t bar0Size,
                                  uint64_t consolePhys, uint64_t consoleLen) {
	if (!bar0Phys || !bar0Size || !consolePhys || consoleLen < 4096ull) return false;
	if (bar0Size > ~0ull - bar0Phys) return false;
	if (consoleLen > bar0Size) return false;
	if (consolePhys < bar0Phys) return false;
	return (consolePhys - bar0Phys) <= (bar0Size - consoleLen);
}

// Early linear display aperture before kernel VRAM workspace (vramBase).
// Small-BAR (<= 256 MiB BAR0) stays strictly bounded at 16 MiB so visible VRAM
// pools remain viable; Full-BAR (> 256 MiB BAR0) reserves 64 MiB so 4K (33.18 MiB)
// and 5K (56.25 MiB) linear scanout modes fit cleanly below vramBase while keeping
// a 128 KiB double-buffered cursor guard strictly below vramBase (rdna4rebar::layout_ok).
constexpr uint64_t kSmallBarMaxBytes               = 256ull << 20;
constexpr uint64_t kNonConsoleWorkspaceBaseBytes   = 16ull << 20;
constexpr uint64_t kFullBarWorkspaceBaseBytes      = 64ull << 20;
constexpr uint64_t kConsoleCursorGuardBytes        = 131072ull;
constexpr uint64_t kMaxNonConsoleApertureBytes     = kNonConsoleWorkspaceBaseBytes - kConsoleCursorGuardBytes;
constexpr uint64_t kMaxFullBarConsoleApertureBytes = kFullBarWorkspaceBaseBytes - kConsoleCursorGuardBytes;
constexpr uint32_t kFallbackConsoleWidth           = 1920u;
constexpr uint32_t kFallbackConsoleHeight          = 1080u;

constexpr bool isFullBarDisplayAperture(uint64_t bar0Size) {
	return bar0Size > kSmallBarMaxBytes;
}

constexpr uint64_t computeEarlyVramBase(uint64_t bar0Size, bool hasBootConsole,
                                        uint64_t consoleOff, uint64_t consoleBytes) {
	const uint64_t minBase = isFullBarDisplayAperture(bar0Size)
	                             ? kFullBarWorkspaceBaseBytes
	                             : kNonConsoleWorkspaceBaseBytes;
	if (!hasBootConsole || consoleBytes == 0ull) return minBase;
	constexpr uint64_t kAlign = 16ull << 20;
	if (consoleOff > ~0ull - consoleBytes) return minBase;
	uint64_t endWithGuard = consoleOff + consoleBytes;
	if (endWithGuard <= ~0ull - kConsoleCursorGuardBytes) {
		endWithGuard += kConsoleCursorGuardBytes;
	}
	if (endWithGuard > ~0ull - (kAlign - 1ull)) return minBase;
	uint64_t base = (endWithGuard + (kAlign - 1ull)) & ~(kAlign - 1ull);
	if (base < minBase) base = minBase;
	return base;
}

struct BootConsolePlan {
	bool     valid           { false };
	bool     ownsBootConsole { false };
	uint64_t consolePhys     { 0ull };
	uint64_t consoleLen      { 0ull };
	uint32_t width           { 0u };
	uint32_t height          { 0u };
	uint32_t rowBytes        { 0u };
};

inline BootConsolePlan planBootConsole(uint64_t bar0Phys, uint64_t bar0Size,
                                       uint64_t videoBaseAddr, uint32_t videoWidth,
                                       uint32_t videoHeight, uint32_t videoRowBytes) {
	BootConsolePlan plan {};
	if (!bar0Phys || bar0Size < 4096ull) return plan;

	const bool fullBar = isFullBarDisplayAperture(bar0Size);
	const uint64_t maxFullBarEnd = (kMaxFullBarConsoleApertureBytes <= bar0Size)
	                                   ? kMaxFullBarConsoleApertureBytes
	                                   : bar0Size;

	const uint64_t phys = consolePhysicalAddress(videoBaseAddr);
	if (phys != 0ull && videoWidth > 0u && videoHeight > 0u) {
		const uint32_t row = (videoRowBytes >= videoWidth * 4u)
		                         ? videoRowBytes
		                         : ((videoWidth * 4u + 255u) & ~255u);
		const uint64_t rawBytes = static_cast<uint64_t>(row) * static_cast<uint64_t>(videoHeight);
		if (rawBytes >= 4096ull && rawBytes <= (~0ull - 0xFFFFull)) {
			uint64_t len = (rawBytes + 0xFFFFull) & ~0xFFFFull;
			if (validateApertureRange(bar0Phys, bar0Size, phys, len)) {
				const uint64_t consoleOff = phys - bar0Phys;
				if (fullBar && consoleOff < maxFullBarEnd &&
				    len < (maxFullBarEnd - consoleOff)) {
					// Full-BAR: expand small GOP boot aperture (e.g. 1024x768 CSM) up to
					// 64 MiB - 128 KiB - consoleOff so 4K/5K linear modes fit cleanly below
					// vramBase = 64 MiB with full double-buffered cursor guard preserved.
					len = maxFullBarEnd - consoleOff;
				}
				plan.valid           = true;
				plan.ownsBootConsole = true;
				plan.consolePhys     = phys;
				plan.consoleLen      = len;
				plan.width           = videoWidth;
				plan.height          = videoHeight;
				plan.rowBytes        = row;
				return plan;
			}
		}
	}

	// Headless or secondary GPU: never borrow another GPU's PE_state.video geometry.
	const uint32_t fbW   = kFallbackConsoleWidth;
	const uint32_t fbH   = kFallbackConsoleHeight;
	const uint32_t fbRow = (fbW * 4u + 255u) & ~255u;
	uint64_t fbLen = fullBar
	                     ? maxFullBarEnd
	                     : ((static_cast<uint64_t>(fbRow) * static_cast<uint64_t>(fbH) + 0xFFFFull) & ~0xFFFFull);
	const uint64_t maxFallback = fullBar ? kMaxFullBarConsoleApertureBytes : kMaxNonConsoleApertureBytes;
	if (fbLen > maxFallback) fbLen = maxFallback;
	if (fbLen > bar0Size) fbLen = bar0Size;
	if (fbLen < 4096ull) return plan;

	plan.valid           = true;
	plan.ownsBootConsole = false;
	plan.consolePhys     = bar0Phys;
	plan.consoleLen      = fbLen;
	plan.width           = fbW;
	plan.height          = fbH;
	plan.rowBytes        = fbRow;
	return plan;
}

// DML2.1 stream normalization helpers (HDMI-primary, ultrawide 3440x1440, upscaled modes).
struct ModesetSurfaceHint {
	uint8_t srcBytesPerPixel = 4u;
	uint8_t swizzleMode      = 0u; // 0 = SW_LINEAR, 3 = SW_64KB_2D
	bool    dccEnable        = false;
};

constexpr ModesetSurfaceHint resolve_modeset_dml_surface(uint8_t queriedBpp,
                                                         uint8_t queriedSwizzle,
                                                         bool queriedDcc,
                                                         bool restoreToLinearConsole = false) {
	ModesetSurfaceHint out {};
	if (restoreToLinearConsole) {
		return out;
	}
	out.srcBytesPerPixel = (queriedBpp == 8u) ? 8u : 4u;
	if (queriedSwizzle == 3u) {
		out.swizzleMode = 3u;
		out.dccEnable   = queriedDcc;
	}
	return out;
}

constexpr uint32_t dmlAlignedPitchPixels(uint32_t pitchPx, uint32_t width,
                                         uint8_t swizzleMode = 0u) {
	const uint32_t base = (pitchPx >= width) ? pitchPx : width;
	const uint32_t alignMask = (swizzleMode == 3u) ? 127u : 31u;
	return (base + alignMask) & ~alignMask;
}

constexpr uint8_t dmlStreamLanes(bool isDp, uint8_t lanes) {
	if (!isDp) return 0u;
	return (lanes == 1u || lanes == 2u || lanes == 4u) ? lanes : 4u;
}

constexpr uint32_t dmlSinglePipeDetTarget(uint32_t dmlDet, uint32_t defaultSegs = 6u,
                                          uint32_t maxSegs = 9u) {
	if (dmlDet == 0u) return defaultSegs;
	if (dmlDet < 3u) return 3u;
	return (dmlDet <= maxSegs) ? dmlDet : maxSegs;
}

inline bool primaryMatchesSnapshot(uint64_t bar0Phys, uint64_t bar0Size,
                                   uint64_t consolePhys, uint64_t consoleLen,
                                   const rdna4peer::Snapshot &snap) {
	if (!validateApertureRange(bar0Phys, bar0Size, consolePhys, consoleLen)) return false;
	if (snap.state != rdna4peer::kStateReady) return false;
	if (bar0Phys != snap.bar0Phys || bar0Size != snap.bar0Size) return false;
	if (consolePhys != snap.consolePhysBase || consoleLen != snap.console.length) return false;
	if (snap.vramLimit == 0ull || snap.vramLimit > snap.bar0Size || snap.vramLimit > snap.vramBytes) return false;
	const uint64_t off = consolePhys - bar0Phys;
	return off == snap.console.offset && off <= snap.vramLimit && consoleLen <= snap.vramLimit - off;
}

inline void buildModeTable(const uint8_t *edidBytes, size_t edidLen,
                           uint32_t consoleW, uint32_t consoleH,
                           uint32_t consoleRowBytes, ModeTable *out,
                           uint64_t maxClockHz = rdna4edidmodes::MaxPixelClockHz,
                           bool sameSizeOnly = false,
                           bool synthesizeRefreshSteps = false,
                           bool capToFramebuffer = true,
                           uint64_t maxApertureBytes = 0ull,
                           bool allowBuiltinHdr10 = false,
                           bool allowScaledModes = false,
                           uint64_t maxBuiltinHdr10PixelClockHz = 0ull) {
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->allowBuiltinHdr10 = allowBuiltinHdr10;
	out->allowScaledModes = allowScaledModes;
	out->maxBuiltinHdr10PixelClockHz = maxBuiltinHdr10PixelClockHz;
	out->consoleWidth = consoleW ? consoleW : 1920u;
	out->consoleHeight = consoleH ? consoleH : 1080u;
	out->consoleRowBytes = (consoleRowBytes >= out->consoleWidth * 4u)
	                           ? consoleRowBytes
	                           : (out->consoleWidth * 4u);

	const size_t n = rdna4edidmodes::build(edidBytes, edidLen,
	                                       out->consoleWidth, out->consoleHeight,
	                                       out->consoleRowBytes, out->list, maxClockHz,
	                                       sameSizeOnly, synthesizeRefreshSteps,
	                                       capToFramebuffer, maxApertureBytes);
	if (n == 0u) {
		out->list.modes[0].modeId = 1u;
		out->list.modes[0].timing =
		    rdna4edidmodes::makeConsoleTiming(out->consoleWidth, out->consoleHeight, 60u);
		out->list.count = 1u;
	}

	out->fromEdid = (edidBytes != nullptr && edidLen >= rdna4edidmodes::BlockSize &&
	                 rdna4edidmodes::baseBlockValid(edidBytes));
	if (out->fromEdid) {
		(void)rdna4edidmodes::edidPhysicalSizeMm(edidBytes, edidLen,
		                                         &out->imageWidthMm, &out->imageHeightMm);
	}
	out->activeModeId = out->list.modes[0].modeId;

	// Prefer the boot ~60 Hz mode matching the console geometry so initial fCurrentMode matches GOP raster.
	uint32_t bestDist = 0xffffffffu;
	for (size_t i = 0u; i < out->list.count; ++i) {
		const rdna4edidmodes::Mode &m = out->list.modes[i];
		if (m.timing.width == out->consoleWidth && m.timing.height == out->consoleHeight) {
			const uint32_t r = m.timing.refreshMilliHz();
			const uint32_t dist = (r >= 60000u) ? (r - 60000u) : (60000u - r);
			if (dist < bestDist) {
				bestDist = dist;
				out->activeModeId = m.modeId;
			}
		}
	}
}

inline void clearInstalledModes(ModeTable &t) {
	t.installedCount = 0u;
}

inline bool upsertInstalledMode(ModeTable &t, const InstalledMode &im, size_t *outSlot = nullptr) {
	if (im.modeId == 0u) return false;
	for (size_t i = 0u; i < t.installedCount; ++i) {
		if (t.installed[i].modeId == im.modeId) {
			t.installed[i] = im;
			if (outSlot) *outSlot = i;
			return true;
		}
	}
	if (t.installedCount >= kMaxInstalledModes) return false;
	const size_t slot = t.installedCount++;
	t.installed[slot] = im;
	if (outSlot) *outSlot = slot;
	return true;
}

inline bool installedModeForId(const ModeTable &t, int32_t modeId, InstalledMode *out) {
	const uint32_t uid = static_cast<uint32_t>(modeId);
	if (uid == 0u) return false;
	for (size_t i = 0u; i < t.installedCount; ++i) {
		if (t.installed[i].modeId == uid) {
			if (out) *out = t.installed[i];
			return true;
		}
	}
	return false;
}

inline bool findBuiltinHdr10Mode(const ModeTable &t, uint32_t uid,
                                 rdna4edidmodes::DetailedTiming *out,
                                 uint32_t *outIdx = nullptr) {
	if (!t.allowBuiltinHdr10 || !isBuiltinHdr10ModeId(uid)) return false;
	const uint32_t baseId = builtinHdr10BaseId(uid);
	for (size_t i = 0u; i < t.list.count; ++i) {
		if (t.list.modes[i].modeId == baseId) {
			if (!modeEligibleForBuiltinHdr10(t, t.list.modes[i].timing)) return false;
			if (out) *out = t.list.modes[i].timing;
			if (outIdx) *outIdx = static_cast<uint32_t>(i);
			return true;
		}
	}
	return false;
}

inline size_t displayModeCount(const ModeTable &t) {
	size_t count = t.list.count;
	if (!t.allowBuiltinHdr10) return count;
	for (size_t i = 0u; i < t.list.count; ++i) {
		const uint32_t id = t.list.modes[i].modeId;
		if (id != 0u && (id & (kDetailedTimingModeIdBit | kBuiltinHdrModeFlag)) == 0u &&
		    modeEligibleForBuiltinHdr10(t, t.list.modes[i].timing)) {
			++count;
		}
	}
	return count;
}

inline size_t copyDisplayModeIds(const ModeTable &t, int32_t *outIds, size_t maxOut) {
	if (!outIds || maxOut == 0u) return 0u;
	size_t written = 0u;
	for (size_t i = 0u; i < t.list.count && written < maxOut; ++i) {
		outIds[written++] = static_cast<int32_t>(t.list.modes[i].modeId);
	}
	if (!t.allowBuiltinHdr10) return written;
	for (size_t i = 0u; i < t.list.count && written < maxOut; ++i) {
		const uint32_t id = t.list.modes[i].modeId;
		if (id != 0u && (id & (kDetailedTimingModeIdBit | kBuiltinHdrModeFlag)) == 0u &&
		    modeEligibleForBuiltinHdr10(t, t.list.modes[i].timing)) {
			outIds[written++] = static_cast<int32_t>(builtinHdr10SiblingId(id));
		}
	}
	return written;
}

inline bool modeIsHdr10(const ModeTable &t, int32_t modeId) {
	InstalledMode im {};
	if (installedModeForId(t, modeId, &im)) return im.isHdr10();
	return findBuiltinHdr10Mode(t, static_cast<uint32_t>(modeId), nullptr, nullptr);
}

inline bool modeForId(const ModeTable &t, int32_t modeId,
                      rdna4edidmodes::DetailedTiming *out,
                      uint32_t *outIdx = nullptr) {
	const uint32_t uid = static_cast<uint32_t>(modeId);
	if (uid == 0u) return false;
	for (size_t i = 0u; i < t.list.count; ++i) {
		if (t.list.modes[i].modeId == uid) {
			if (out) *out = t.list.modes[i].timing;
			if (outIdx) *outIdx = static_cast<uint32_t>(i);
			return true;
		}
	}
	if (findBuiltinHdr10Mode(t, uid, out, outIdx)) return true;
	for (size_t i = 0u; i < t.installedCount; ++i) {
		if (t.installed[i].modeId == uid) {
			if (out) *out = t.installed[i].timing;
			if (outIdx) *outIdx = static_cast<uint32_t>(t.list.count + i);
			return true;
		}
	}
	return false;
}

inline void nativeModeDimensions(const ModeTable &t, uint32_t *outW, uint32_t *outH) {
	uint32_t w = t.consoleWidth;
	uint32_t h = t.consoleHeight;
	if (t.fromEdid && t.list.count > 0u) {
		bool foundPref = false;
		for (size_t i = 0u; i < t.list.count; ++i) {
			const auto &dt = t.list.modes[i].timing;
			if (dt.preferred && dt.width > 0u && dt.height > 0u) {
				w = dt.width;
				h = dt.height;
				foundPref = true;
				break;
			}
		}
		if (!foundPref && t.list.modes[0].timing.width > 0u && t.list.modes[0].timing.height > 0u) {
			w = t.list.modes[0].timing.width;
			h = t.list.modes[0].timing.height;
		}
	}
	if (outW) *outW = w;
	if (outH) *outH = h;
}

// Shared kDisplayModeNativeFlag policy for modeInfoForId() and validateDetailedTiming():
// match EDID preferred panel dimensions (falling back to console size only when !fromEdid),
// and exclude scaled, rotated, and HDR10 variants.
inline bool isNativeSdrMode(const ModeTable &t,
                            uint32_t width,
                            uint32_t height,
                            bool isScaled,
                            bool isRotated,
                            bool isHdr10) {
	if (isScaled || isRotated || isHdr10 || width == 0u || height == 0u) return false;
	uint32_t natW = 0u, natH = 0u;
	nativeModeDimensions(t, &natW, &natH);
	return natW != 0u && natH != 0u && width == natW && height == natH;
}

inline bool modeInfoForId(const ModeTable &t, int32_t modeId, ModeInfoSummary *out,
                          bool allow30 = false) {
	if (!out) return false;
	rdna4edidmodes::DetailedTiming m {};
	uint32_t idx = 0u;
	if (!modeForId(t, modeId, &m, &idx)) return false;

	InstalledMode im {};
	const bool isInstalled = installedModeForId(t, modeId, &im);
	const bool isBuiltinHdr = !isInstalled &&
	                          findBuiltinHdr10Mode(t, static_cast<uint32_t>(modeId), nullptr, nullptr);

	*out = ModeInfoSummary {};
	out->nominalWidth = isInstalled ? im.nominalWidth() : m.width;
	out->nominalHeight = isInstalled ? im.nominalHeight() : m.height;
	out->refreshFixed16_16 = m.refresh1616();
	out->maxDepthIndex = allow30 ? 1u : 0u;
	out->imageWidthMm = t.imageWidthMm;
	out->imageHeightMm = t.imageHeightMm;
	// Valid | Safe (0x3); Default (0x4) only on activeModeId (never HDR10);
	// Native (0x02000000) only on unscaled, unrotated SDR native-panel matches (never HDR10).
	out->flags = 0x3u;
	if (!isInstalled && !isBuiltinHdr && static_cast<uint32_t>(modeId) == t.activeModeId) {
		out->flags |= 0x4u;
	}
	const bool isScaled  = isInstalled && im.isScaled();
	const bool isRotated = isInstalled && im.isRotated();
	const bool isHdr10   = isBuiltinHdr || (isInstalled && im.isHdr10());
	if (isNativeSdrMode(t, m.width, m.height, isScaled, isRotated, isHdr10)) {
		out->flags |= 0x02000000u;
	}
	return true;
}

inline bool pixelSpecForMode(const ModeTable &t, int32_t modeId, int32_t depth,
                             bool isSystemAperture, PixelSpec *out,
                             bool allow30 = false,
                             bool physicalConsoleOnly = false) {
	if (!out || !isSystemAperture) return false;
	if (depth != 0 && !(depth == 1 && allow30)) return false;
	rdna4edidmodes::DetailedTiming m {};
	if (!modeForId(t, modeId, &m)) return false;

	uint32_t effWidth = m.width;
	if (!physicalConsoleOnly) {
		InstalledMode im {};
		if (installedModeForId(t, modeId, &im) && im.nominalWidth() > effWidth) {
			effWidth = im.nominalWidth();
		}
	}

	*out = PixelSpec {};
	const uint64_t minBytes64 = static_cast<uint64_t>(effWidth) * 4ULL;
	if (minBytes64 == 0ULL || minBytes64 > UINT32_MAX - 255ULL) return false;
	const uint32_t minBytes = static_cast<uint32_t>(minBytes64);
	if (m.width == t.consoleWidth && m.height == t.consoleHeight &&
	    t.consoleRowBytes >= minBytes) {
		out->bytesPerRow = t.consoleRowBytes;
	} else {
		out->bytesPerRow = (minBytes + 255u) & ~255u;
	}
	const uint64_t planeBytes64 = static_cast<uint64_t>(out->bytesPerRow) * static_cast<uint64_t>(m.height);
	if (planeBytes64 == 0ULL || planeBytes64 > UINT32_MAX) return false;
	out->bytesPerPlane = static_cast<uint32_t>(planeBytes64);
	out->bitsPerPixel = 32u;
	out->pixelType = 2u;  // kIORGBDirectPixels
	out->componentCount = 3u;
	if (depth == 1) {
		out->bitsPerComponent = 10u;
		out->componentMasks[0] = 0x3FF00000u;
		out->componentMasks[1] = 0x000FFC00u;
		out->componentMasks[2] = 0x000003FFu;
		memcpy(out->pixelFormat, kPixelFmt30, sizeof(kPixelFmt30));
	} else {
		out->bitsPerComponent = 8u;
		out->componentMasks[0] = 0x00FF0000u;
		out->componentMasks[1] = 0x0000FF00u;
		out->componentMasks[2] = 0x000000FFu;
		memcpy(out->pixelFormat, kPixelFmt32, sizeof(kPixelFmt32));
	}
	out->activeWidth = m.width;
	out->activeHeight = m.height;
	return true;
}

inline bool timingSpecForMode(const ModeTable &t, int32_t modeId, TimingSpec *out) {
	if (!out) return false;
	rdna4edidmodes::DetailedTiming m {};
	if (!modeForId(t, modeId, &m)) return false;

	*out = TimingSpec {};
	out->pixelClockHz = m.pixelClockHz;
	out->hActive = m.width;
	out->hBlank = m.hBlank;
	out->hSyncOffset = m.hSyncOffset;
	out->hSyncWidth = m.hSyncWidth;
	out->vActive = m.height;
	out->vBlank = m.vBlank;
	out->vSyncOffset = m.vSyncOffset;
	out->vSyncWidth = m.vSyncWidth;
	out->hPositive = m.hPositive;
	out->vPositive = m.vPositive;
	return true;
}

struct BuiltinTimingWireInfo {
	uint32_t numLinks;
	TimingColorInfo color;
};

// Restrict CoreDisplay wire colorimetry (NativeRGB/BT709/BT2020) and >165 MHz numLinks=2
// strictly to DisplayID / CVT-RB2 built-in modes when HDR10 siblings are active; standard
// EDID/CTA/Console built-in modes keep the pre-sibling legacy values (numLinks=1, SDR/sRGB
// from live linkBpc) so they never shadow CoreDisplay's installed 0x80001xxx catalog
// (including Default mode 0x80001000).
inline bool builtinTimingWireInfoForMode(const ModeTable &t,
                                         int32_t modeId,
                                         uint8_t sinkBpc,
                                         uint8_t linkBpc,
                                         uint8_t colorCap,
                                         bool canUpgradeLinkBpc,
                                         bool isDp,
                                         BuiltinTimingWireInfo *out) {
	if (!out) return false;
	rdna4edidmodes::DetailedTiming dt {};
	if (!modeForId(t, modeId, &dt)) return false;
	if (installedModeForId(t, modeId, nullptr)) return false;

	if (t.allowBuiltinHdr10 && modeEligibleForBuiltinHdr10(dt)) {
		const bool isHdr10 = modeIsHdr10(t, modeId);
		const uint8_t effLinkBpc = effective30BitLinkBpc(canUpgradeLinkBpc, linkBpc, colorCap);
		const uint8_t effBpc = (sinkBpc < effLinkBpc) ? sinkBpc : effLinkBpc;
		out->numLinks = builtinTimingNumLinks(dt.pixelClockHz);
		out->color = builtinTimingColorInfo(effBpc, isDp, isHdr10);
		return true;
	}

	const uint8_t legacyBpc = (linkBpc < colorCap) ? linkBpc : colorCap;
	out->numLinks = 1u;
	out->color = timingColorInfoForBpc(legacyBpc, /*hdrActive=*/false);
	return true;
}

inline bool sliceDdcBlock(const uint8_t *edid, size_t edidLen, uint32_t blockNumber,
                          uint8_t out[rdna4edidmodes::BlockSize]) {
	if (!edid || !out || blockNumber == 0u || blockNumber > rdna4edidmodes::MaxBlocks) return false;
	if (!rdna4edidmodes::baseBlockValid(edid)) return false;
	const size_t offset = static_cast<size_t>(blockNumber - 1u) * rdna4edidmodes::BlockSize;
	if (offset > edidLen || (edidLen - offset) < rdna4edidmodes::BlockSize) return false;
	const uint8_t *blk = edid + offset;
	if (!rdna4edidmodes::blockChecksumOk(blk)) return false;
	memcpy(out, blk, rdna4edidmodes::BlockSize);
	return true;
}

// True when DCN hardware discovery sees at least one active OTG or HPD-sensed port.
constexpr bool dcn_discovery_has_display_candidate(bool anyLitOtg, uint32_t hpdSenseMask) {
	return anyLitOtg || (hpdSenseMask != 0u);
}

enum class PrimaryBringupAction : uint8_t {
	KeepLive = 0u,
	ColdBringup,
	HeadlessDisconnected,
};

constexpr PrimaryBringupAction decide_primary_bringup_action(bool foundLiveOutput,
                                                             bool anyHpdSense) {
	if (foundLiveOutput) return PrimaryBringupAction::KeepLive;
	return anyHpdSense ? PrimaryBringupAction::ColdBringup
	                   : PrimaryBringupAction::HeadlessDisconnected;
}

// Fail-closed connection predicate: if no live GOP output exists, primary FB stays
// disconnected unless AtomBIOS cold-bringup succeeded, preventing WindowServer from
// binding an unlit OTG0.
constexpr bool primary_connected_after_bringup(bool foundLiveOutput,
                                               bool coldBringupSucceeded) {
	return foundLiveOutput || coldBringupSucceeded;
}

// DPMS hardware transitions (DCN/DMUB/SMU/timer re-arms) are forbidden once S3 sleep,
// S5 shutdown/restart, or transition-blocking has begun, or when MMIO is inaccessible.
// Software power-state fields still update and return success immediately so
// IOFramebuffer::checkPowerWork() acknowledges IOPMrootDomain without stalling.
constexpr bool dpms_hw_allowed(bool stopping,
                               bool systemSleeping,
                               bool transitionsBlocked,
                               bool mmioAccessible) {
	return !stopping && !systemSleeping && !transitionsBlocked && mmioAccessible;
}

inline rdna4peer::PrimaryView makePrimaryView(const rdna4peer::Snapshot &snap,
                                              uint64_t fbEntryId) {
	rdna4peer::PrimaryView p {};
	p.version = rdna4peer::kVersion;
	p.asic = snap.asic;
	p.vendor = snap.vendor;
	p.device = snap.device;
	p.generation = snap.generation;
	p.providerEntryID = snap.providerEntryID;
	p.fbEntryID = fbEntryId;
	p.bar0Phys = snap.bar0Phys;
	p.bar0Size = snap.bar0Size;
	p.consolePhysBase = snap.consolePhysBase;
	p.consoleVramOffset = snap.console.offset;
	p.consoleLength = snap.console.length;
	p.consoleWidth = snap.consoleWidth;
	p.consoleHeight = snap.consoleHeight;
	p.consoleRowBytes = snap.consoleRowBytes;
	p.consoleDepth = 32u;
	p.modeWidth = snap.consoleWidth;
	p.modeHeight = snap.consoleHeight;
	p.modeRowBytes = snap.consoleRowBytes;
	p.modeDepth = 32u;
	p.displayIndex = 0u;
	p.head = 0u;
	p.otg = 0u;
	return p;
}

struct LivePipeGeom {
    bool     valid       { false };
    uint32_t hActive     { 0u };
    uint32_t vActive     { 0u };
    uint32_t hTotal      { 0u };
    uint32_t vTotal      { 0u };
    uint32_t optcWidth   { 0u };
    uint32_t dsclSclMode { 0u };
    uint32_t dsclRecoutW { 0u };
    uint32_t dsclRecoutH { 0u };
    uint32_t hubpVpW     { 0u };
    uint32_t hubpVpH     { 0u };
    bool     odmCombined { false };
};

// Detect when live hardware OTG/OPTC/DSCL/HUBP geometry diverges from the target
// timing (for example, UEFI GOP driving a 4K TV at 3840x2160 with 2x DSCL upscaling
// while PE_Video reports 1920x1080). Forces a full DML2.1 HUBP/DSCL/OPTC resize so
// OTG is never reprogrammed out from under mismatched DSCL/OPTC/HUBP registers.
constexpr bool live_hw_pipe_geom_mismatch(const LivePipeGeom &hw,
                                          uint32_t targetW, uint32_t targetH,
                                          uint32_t targetHTotal, uint32_t targetVTotal,
                                          bool wantOdmCombine) {
    if (!hw.valid || targetW == 0u || targetH == 0u) return false;
    if (hw.hActive != targetW || hw.vActive != targetH) return true;
    if (targetHTotal > 0u && hw.hTotal != targetHTotal) return true;
    if (targetVTotal > 0u && hw.vTotal != targetVTotal) return true;
    if (hw.odmCombined != wantOdmCombine) return true;
    if ((hw.dsclSclMode & 0x7u) != 0u) return true;
    if (!hw.odmCombined && !wantOdmCombine) {
        if (hw.optcWidth > 0u && hw.optcWidth != targetW) return true;
        if (hw.dsclRecoutW > 0u && (hw.dsclRecoutW != targetW || hw.dsclRecoutH != targetH)) return true;
        if (hw.hubpVpW > 0u && (hw.hubpVpW != targetW || hw.hubpVpH != targetH)) return true;
    }
    return false;
}

// Resolve an approximate pixel clock (kHz) for a live UEFI-lit OTG geometry so
// boot-time HDMI rollback has the real prior PHY clock before the first modeset.
inline uint32_t infer_live_otg_pixel_clock_khz(const ModeTable &table,
                                               const LivePipeGeom &hw) {
    if (!hw.valid || hw.hActive == 0u || hw.vActive == 0u || hw.hTotal == 0u || hw.vTotal == 0u) {
        return 0u;
    }
    uint32_t bestDist = 0xFFFFFFFFu;
    uint32_t bestKhz  = 0u;
    for (size_t i = 0u; i < table.list.count; ++i) {
        const rdna4edidmodes::DetailedTiming &t = table.list.modes[i].timing;
        if (t.width == hw.hActive && t.height == hw.vActive &&
            t.hTotal() == hw.hTotal && t.vTotal() == hw.vTotal &&
            t.pixelClockHz >= 1000ull) {
            const uint32_t r = t.refreshMilliHz();
            const uint32_t dist = (r >= 60000u) ? (r - 60000u) : (60000u - r);
            if (dist < bestDist) {
                bestDist = dist;
                bestKhz = static_cast<uint32_t>((t.pixelClockHz + 500ull) / 1000ull);
            }
        }
    }
    if (bestKhz > 0u) return bestKhz;
    for (size_t i = 0u; i < table.list.count; ++i) {
        const rdna4edidmodes::DetailedTiming &t = table.list.modes[i].timing;
        if (t.width == hw.hActive && t.height == hw.vActive && t.pixelClockHz >= 1000ull) {
            const uint32_t r = t.refreshMilliHz();
            const uint32_t dist = (r >= 60000u) ? (r - 60000u) : (60000u - r);
            if (dist < bestDist) {
                bestDist = dist;
                bestKhz = static_cast<uint32_t>((t.pixelClockHz + 500ull) / 1000ull);
            }
        }
    }
    if (bestKhz > 0u) return bestKhz;
    const uint64_t estHz = static_cast<uint64_t>(hw.hTotal) * static_cast<uint64_t>(hw.vTotal) * 60ull;
    return static_cast<uint32_t>((estHz + 500ull) / 1000ull);
}

// Refuse to unpin UCLK when live hardware OTG active dimensions diverge from the
// software timing used to compute DET0 buffer and vblank durations (e.g., UEFI GOP
// scanning 3840x2160 with 2x DSCL behind a 1920x1080 PE_Video console before the first modeset).
constexpr bool uclk_unpin_otg_geom_matches(bool liveValid,
                                           uint32_t liveHActive, uint32_t liveVActive,
                                           uint32_t timingW, uint32_t timingH) {
    if (!liveValid || timingW == 0u || timingH == 0u) return true;
    return liveHActive == timingW && liveVActive == timingH;
}

// IOFramebuffer::handleEvent() sequence for kIOPowerAttribute transitions across
// sleep (0), doze / display-sleep (1), and active wake (2), matching
// IOGraphicsFamily's sleep/wake notification contract.
// Passing info=(void*)1 for WillSleep updates IOFramebuffer sleep state without
// duplicating IOFramebuffer::systemWork()'s (kIOFBNotifyWillSleep, NULL).
// Passing info=(void*)1 for DidWake on every 0 -> >=1 transition (including 0 -> 1
// doze/DarkWake) triggers restoreFramebuffer(4) and delivers (kIOFBNotifyDidWake, NULL)
// to IOAccelDisplayPipe so IOAccelDisplayMachine re-enables IOGraphicsAccelerator2.
struct FbPowerEventPlan {
    bool preWillPowerOff  { false }; // kIOFBNotifyWillPowerOff (7, nullptr)
    bool preWillSleep     { false }; // kIOFBNotifyWillSleep    (3, (void*)1)
    bool preWillPowerOn   { false }; // kIOFBNotifyWillPowerOn  (6, nullptr)
    bool postDidPowerOff  { false }; // kIOFBNotifyDidPowerOff  (5, nullptr)
    bool postDidWake      { false }; // kIOFBNotifyDidWake      (4, (void*)1)
    bool postDidPowerOn   { false }; // kIOFBNotifyDidPowerOn   (8, nullptr)
};

constexpr FbPowerEventPlan plan_fb_power_events(uint32_t prevState, uint32_t nextState) {
    const uint32_t prev = (prevState > 2u) ? 2u : prevState;
    const uint32_t next = (nextState > 2u) ? 2u : nextState;
    FbPowerEventPlan p {};
    if (prev == next) return p;
    if (next == 0u) {
        p.preWillPowerOff = true;
        p.preWillSleep    = true;
        p.postDidPowerOff = true;
    } else if (prev == 0u) {
        p.preWillPowerOn  = true;
        p.postDidWake     = true;
        p.postDidPowerOn  = true;
    } else if (prev >= 2u && next == 1u) {
        p.preWillPowerOff = true;
    } else if (prev == 1u && next >= 2u) {
        p.postDidPowerOn  = true;
    }
    return p;
}

inline bool need_modeset_dml_resize(bool geomChanged, bool isDp,
                                    bool useOdmCombine, bool wasOdmCombined,
                                    uint64_t targetPixClkHz, uint64_t curPixClkHz,
                                    bool forceDmlResize = false) {
    (void)isDp;
    if (forceDmlResize) return true;
    if (geomChanged) return true;
    if (useOdmCombine || wasOdmCombined) return true;
    if (curPixClkHz > 0ull && targetPixClkHz != curPixClkHz) return true;
    return false;
}

// Post-S3 / post-D3cold primary display wake action selector:
// After D3cold or BACO reset, DCN 4.01 clocks/PLLs/OTGs/HUBPs/PHYs are completely cold
// (`liveFound == false`), so calling live applyMode() fails captureSnapshot() with status=1.
// Cold DCN MUST execute full AtomBIOS cold-bringup before any runtime mode/depth restore.
enum class PrimaryS3WakeAction : uint8_t {
    ColdBringup     = 0u, // DCN is cold (!liveFound): run coldBringupPrimaryLocked + mode restore
    DpmsUnblankLive = 1u, // DCN stayed live & DPMS was blanked & OS wants display ON
    FastWakeLive    = 2u, // DCN stayed live & not DPMS-blanked: fast plane/DIG check
    StayBlankedLive = 3u, // DCN stayed live & OS wants display OFF (DarkWake / DPMS blank)
};

constexpr PrimaryS3WakeAction decide_primary_s3_wake_action(bool liveFound,
                                                            bool dpmsBlanked,
                                                            bool shouldBeOn) {
    if (!liveFound) return PrimaryS3WakeAction::ColdBringup;
    if (!shouldBeOn) return PrimaryS3WakeAction::StayBlankedLive;
    return dpmsBlanked ? PrimaryS3WakeAction::DpmsUnblankLive
                       : PrimaryS3WakeAction::FastWakeLive;
}

constexpr bool timing_matches_for_wake(const rdna4edidmodes::DetailedTiming &a,
                                       const rdna4edidmodes::DetailedTiming &b) {
    if (a.width != b.width || a.height != b.height) return false;
    if (a.hBlank != b.hBlank || a.vBlank != b.vBlank) return false;
    const uint64_t diff = (a.pixelClockHz >= b.pixelClockHz)
                              ? (a.pixelClockHz - b.pixelClockHz)
                              : (b.pixelClockHz - a.pixelClockHz);
    return diff <= 10000ull;
}

// Resolve the target mode ID to restore after post-D3cold cold-bringup rebuilt ModeTable.
// Preserves the exact pre-S3 modeId (including CoreDisplay 0x80001xxx installed modes)
// whenever the same EDID reappeared; falls back to matching width/height/refresh or activeModeId.
inline uint32_t resolve_s3_wake_target_mode(const ModeTable &t,
                                            int32_t savedModeId,
                                            bool hadSavedTiming,
                                            const rdna4edidmodes::DetailedTiming &savedTiming,
                                            bool sameEdid) {
    if (sameEdid && modeForId(t, savedModeId, nullptr)) {
        return static_cast<uint32_t>(savedModeId);
    }
    if (hadSavedTiming) {
        const uint32_t wantMhz = savedTiming.refreshMilliHz();
        uint32_t bestId = 0u;
        uint32_t bestDist = 0xFFFFFFFFu;
        for (size_t i = 0u; i < t.list.count; ++i) {
            const rdna4edidmodes::Mode &m = t.list.modes[i];
            if (m.timing.width != savedTiming.width || m.timing.height != savedTiming.height) {
                continue;
            }
            const uint32_t mhz = m.timing.refreshMilliHz();
            const uint32_t dist = (mhz >= wantMhz) ? (mhz - wantMhz) : (wantMhz - mhz);
            if (dist < bestDist) {
                bestDist = dist;
                bestId = m.modeId;
            }
        }
        if (bestId != 0u && bestDist <= 500u) {
            return bestId;
        }
    }
    return t.activeModeId;
}

// Native IOGraphicsFamily boot-console handoff and WSAA transactional Defer helpers.
// Matches IOFramebuffer::findConsole() ('vrsv'), IOFramebuffer::initFB() ("AAPL,boot-display"),
// IOFramebuffer::setWSAAAttribute() ('wsrv' / 'wsaa', states 0..4, transactional bit 0x10),
// and Apple's native framebuffer Defer coalescing across states {2, 3, 4}.
constexpr uint32_t kFbAttrWsrv           = 0x77737276u; // 'wsrv' (kIOWSAAttribute)
constexpr uint32_t kFbAttrWsaa           = 0x77736161u; // 'wsaa' (legacy alias)
constexpr uint32_t kWsaaStateMask        = 0x0000000Fu;
constexpr uint32_t kWsaaTransactionalBit = 0x00000010u; // kIOWSAA_Transactional
constexpr uint32_t kWsaaUnaccelerated    = 0u;
constexpr uint32_t kWsaaAccelerated      = 1u;
constexpr uint32_t kWsaaDeferStart       = 2u;
constexpr uint32_t kWsaaDeferEnd         = 3u;
constexpr uint32_t kWsaaDeferToOpen      = 4u;

constexpr bool should_publish_boot_display(bool ownsBootConsole, uint64_t consolePhys) {
    return ownsBootConsole && consolePhys != 0ull;
}

constexpr uint32_t vram_save_attribute_value(bool ownsBootConsole, bool displayConnected) {
    return (ownsBootConsole && displayConnected) ? 1u : 0u;
}

constexpr bool wsaa_state_valid(uint64_t rawValue) {
    return (rawValue & kWsaaStateMask) <= kWsaaDeferToOpen;
}

constexpr bool wsaa_state_is_defer(uint32_t wsaaState) {
    const uint32_t s = wsaaState & kWsaaStateMask;
    return s >= kWsaaDeferStart && s <= kWsaaDeferToOpen;
}

enum class WsaaTransitionAction : uint8_t {
    Invalid     = 0u,
    NoChange    = 1u,
    EnterDefer  = 2u,
    CommitFlush = 3u,
    ActiveOnly  = 4u,
    AbortDefer  = 5u,
};

constexpr WsaaTransitionAction classify_wsaa_transition(uint32_t prevState, uint64_t nextRawValue) {
    if (!wsaa_state_valid(nextRawValue)) return WsaaTransitionAction::Invalid;
    const uint32_t prev = prevState & kWsaaStateMask;
    const uint32_t next = static_cast<uint32_t>(nextRawValue & kWsaaStateMask);
    if (prev == next) return WsaaTransitionAction::NoChange;
    if (wsaa_state_is_defer(next)) return WsaaTransitionAction::EnterDefer;
    if (wsaa_state_is_defer(prev)) {
        return (next == kWsaaUnaccelerated) ? WsaaTransitionAction::AbortDefer
                                            : WsaaTransitionAction::CommitFlush;
    }
    return WsaaTransitionAction::ActiveOnly;
}

// Monotonic safety deadline so an abandoned WSAA Defer state cannot permanently
// stall primary DisplayPipe flips.
constexpr uint64_t kWsaaDeferMaxHoldNs = 5000000000ULL;

constexpr bool wsaa_defer_expired(bool deferred, uint64_t enterNs, uint64_t nowNs,
                                  uint64_t maxHoldNs = kWsaaDeferMaxHoldNs) {
    return deferred && enterNs != 0ull && nowNs >= enterNs && (nowNs - enterNs) >= maxHoldNs;
}

// The watchdog may drop Defer only while no mode is staged. A staged mode is already the
// software mode, so dropping it would leave the old one on screen until the next modeset.
constexpr bool wsaa_watchdog_may_reset(uint32_t wsaaState, bool modeStaged,
                                       uint64_t enterNs, uint64_t nowNs) {
    return !modeStaged && wsaa_defer_expired(wsaa_state_is_defer(wsaaState), enterNs, nowNs);
}

// Lock-free WSAA Defer mirror evaluated under disp_pipe_lock / ScopedOtgUpdateLock
// without IOService retain/release. Encodes active state and monotonic entry timestamp
// in one 64-bit word (0 = inactive) so CAS expiration cannot clobber a newer epoch.
struct WsaaDeferMirror {
    alignas(8) volatile uint64_t startNs { 0ull };

    void set(bool deferred, uint64_t nowNs) {
        if (!deferred) {
            __atomic_store_n(&startNs, 0ull, __ATOMIC_RELEASE);
            return;
        }
        const uint64_t stamp = (nowNs != 0ull) ? nowNs : 1ull;
        uint64_t expected = 0ull;
        (void)__atomic_compare_exchange_n(&startNs, &expected, stamp,
                                          false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    void clear() {
        __atomic_store_n(&startNs, 0ull, __ATOMIC_RELEASE);
    }

    bool active() const {
        return __atomic_load_n(&startNs, __ATOMIC_ACQUIRE) != 0ull;
    }

    bool queryAndEnforceWatchdog(uint64_t nowNs, bool *expiredOut = nullptr,
                                 uint64_t *elapsedMsOut = nullptr,
                                 uint64_t maxHoldNs = kWsaaDeferMaxHoldNs) {
        if (expiredOut) *expiredOut = false;
        if (elapsedMsOut) *elapsedMsOut = 0ull;
        const uint64_t enterNs = __atomic_load_n(&startNs, __ATOMIC_ACQUIRE);
        if (enterNs == 0ull) return false;
        if (!wsaa_defer_expired(true, enterNs, nowNs, maxHoldNs)) return true;

        uint64_t expected = enterNs;
        if (__atomic_compare_exchange_n(&startNs, &expected, 0ull,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (expiredOut) *expiredOut = true;
            if (elapsedMsOut) *elapsedMsOut = (nowNs - enterNs) / 1000000ull;
            return false;
        }
        return (expected != 0ull) && !wsaa_defer_expired(true, expected, nowNs, maxHoldNs);
    }
};

constexpr bool gamma_should_noop_success(bool hdrActive, uint32_t wsaaState,
                                         bool displayPipeArmed = false) {
    return hdrActive || wsaa_state_is_defer(wsaaState) || (displayPipeArmed && hdrActive);
}

// 32-bit direct-color modes (IO32BitDirectPixels / IO30BitDirectPixels) do not use indexed
// hardware CLUT palettes; legacy setCLUTWithEntries() returns kIOReturnSuccess as a no-op.
constexpr bool clut_should_noop_direct_color(uint32_t consoleDepthBits, int32_t currentDepth) {
    return consoleDepthBits == 32u || currentDepth == 0 || currentDepth == 1;
}

// Primary DisplayPipe flips hold back while DCN is in a modeset/HDR transition or while
// WSAA is in Defer (states 2..4), so 10-bit PQ
// WindowServer surfaces never scan out before deferred plane format + HDR10 SDP commit.
constexpr bool primary_pipe_should_hold_flips(bool displayTransitionBusy,
                                              bool wsaaDeferActive) {
    return displayTransitionBusy || wsaaDeferActive;
}

// ---- PM Domain Overrides, 'pwrs'/'spwr', DarkWake & Hibernate/Boot Parity ----
constexpr uint32_t kFbAttrPowerState      = 0x70777273u; // 'pwrs' (kIOPowerStateAttribute)
constexpr uint32_t kFbAttrPower           = 0x706f7772u; // 'powr' (kIOPowerAttribute)
constexpr uint32_t kFbAttrSystemPower     = 0x73707772u; // 'spwr' (kIOSystemPowerAttribute)
constexpr uint32_t kFbAttrDsdp            = 0x64736470u; // 'dsdp' (Secondary Data Packet)
constexpr uint32_t kFbAttrVrrState        = 0x76727273u; // 'vrrs' (VRR state)
constexpr uint32_t kFbAttrFsRate          = 0x66737274u; // 'fsrt' (FreeSync/VRR rate info)
constexpr uint32_t kFbAttrTxInfo          = 0x74786e69u; // 'txni' (Transaction/pipe info)
constexpr uint32_t kFbAttrHdcpStatus      = 0x68646373u; // 'hdcs' (HDCP status)
constexpr uint32_t kFbAttrTriageState     = 0x74677374u; // 'tgst' (Triage state)

constexpr uint32_t kPmFlagPowerOn         = 0x00000002u; // kIOPMPowerOn
constexpr uint32_t kPmFlagDoze            = 0x00000400u; // kIOPMDoze
constexpr uint32_t kPmFlagRootDomainState = 0x00000200u; // kIOPMRootDomainState
constexpr uint32_t kPmFlagDeviceUsable    = 0x00008000u; // kIOPMDeviceUsable

constexpr uint32_t kPmStateOff            = 0u;
constexpr uint32_t kPmStateDoze           = 1u;
constexpr uint32_t kPmStateOn             = 2u;

// IOKit system power message codes delivered via kIOSystemPowerAttribute ('spwr').
constexpr uint32_t kSysPowerMsgWillPowerOff   = 0xe0000250u;
constexpr uint32_t kSysPowerMsgWillSleep      = 0xe0000280u;
constexpr uint32_t kSysPowerMsgHasPoweredOn   = 0xe0000300u;
constexpr uint32_t kSysPowerMsgWillRestart    = 0xe0000310u;

constexpr uint32_t max_capability_for_domain_state(uint32_t domainState) {
    if ((domainState & kPmFlagPowerOn) == 0u) return kPmStateOff;
    if ((domainState & kPmFlagDoze) != 0u) return kPmStateDoze;
    return kPmStateOn;
}

constexpr uint32_t initial_power_state_for_domain_state(uint32_t domainState, bool darkWake) {
    if ((domainState & kPmFlagPowerOn) == 0u) return kPmStateOff;
    if (darkWake || (domainState & kPmFlagDoze) != 0u) return kPmStateDoze;
    return kPmStateOn;
}

constexpr uint32_t power_state_for_domain_state(uint32_t domainState,
                                                uint32_t currentPowerState,
                                                bool darkWake) {
    if ((domainState & kPmFlagPowerOn) == 0u) return kPmStateOff;
    if (darkWake || (domainState & kPmFlagDoze) != 0u) return kPmStateDoze;
    if (currentPowerState == kPmStateOff || currentPowerState > kPmStateOn) return kPmStateOn;
    return currentPowerState;
}

enum class SystemPowerAttrAction : uint8_t {
    ForwardBase     = 0u,
    ShutdownQuiesce = 1u,
    SleepQuiesce    = 2u,
    WakeResume      = 3u,
};

constexpr SystemPowerAttrAction classify_system_power_attr(uint64_t value) {
    if (value == 0ull || value == kSysPowerMsgWillPowerOff || value == kSysPowerMsgWillRestart) {
        return SystemPowerAttrAction::ShutdownQuiesce;
    }
    if (value == kSysPowerMsgWillSleep) {
        return SystemPowerAttrAction::SleepQuiesce;
    }
    if (value == 1ull || value == kSysPowerMsgHasPoweredOn) {
        return SystemPowerAttrAction::WakeResume;
    }
    return SystemPowerAttrAction::ForwardBase;
}

// Clear WSAA Defer on any sleep/off power transition or system shutdown/sleep message so
// hardware never remains stuck in Defer across DPMS, S3, or shutdown.
constexpr bool wsaa_defer_should_clear_on_power_attr(uint32_t attribute, uint64_t value) {
    if (attribute == kFbAttrPower || attribute == kFbAttrPowerState) {
        return value == 0ull;
    }
    if (attribute == kFbAttrSystemPower) {
        const SystemPowerAttrAction act = classify_system_power_attr(value);
        return act == SystemPowerAttrAction::ShutdownQuiesce ||
               act == SystemPowerAttrAction::SleepQuiesce;
    }
    return false;
}

// DarkWake / Hibernate / startup-handoff boot state classification.
constexpr uint32_t kHibernateStateInactive   = 0u;
constexpr uint32_t kHibernateStateHibernating = 1u;
constexpr uint32_t kHibernateStateWaking     = 2u;
constexpr uint32_t kBootGrayBlackTheme       = 0x00000000u;
constexpr uint32_t kBootGrayLightTheme       = 0x00bfbfbfu;

struct HibernateBootState {
    uint32_t hibernateState { 0u };
    uint32_t efiGfxStatus   { 0u };
    bool     previewActive  { false };
    bool     darkWake       { false };
    bool     hasStartupTiming { false };
    uint32_t grayValue      { kBootGrayBlackTheme };
    bool     publishGrayValue { false };
};

constexpr bool is_hibernate_resuming(uint32_t hibernateState) {
    return hibernateState == kHibernateStateWaking;
}

constexpr uint32_t resolve_boot_gray_value(bool hasExplicitGray, uint32_t explicitGray,
                                           bool blackBootTheme = true) {
    if (hasExplicitGray) return explicitGray;
    return blackBootTheme ? kBootGrayBlackTheme : kBootGrayLightTheme;
}

constexpr HibernateBootState classify_hibernate_boot_state(uint32_t hibernateState,
                                                           uint32_t efiGfxStatus,
                                                           bool previewActive,
                                                           bool darkWake,
                                                           bool ownsBootConsole,
                                                           uint64_t consolePhys,
                                                           bool hasStartupTiming,
                                                           bool hasExplicitGray,
                                                           uint32_t explicitGray,
                                                           bool blackBootTheme = true) {
    HibernateBootState st {};
    st.hibernateState   = hibernateState;
    st.efiGfxStatus     = efiGfxStatus;
    st.previewActive    = previewActive;
    st.darkWake         = darkWake;
    st.hasStartupTiming = hasStartupTiming;
    st.grayValue        = resolve_boot_gray_value(hasExplicitGray, explicitGray, blackBootTheme);
    st.publishGrayValue = should_publish_boot_display(ownsBootConsole, consolePhys);
    return st;
}

// ---- Strictly Validated Secondary Data Packet ('dsdp') Helpers ----
constexpr size_t kSdpHeaderBytes  = 4u;
constexpr size_t kSdpPayloadBytes = 32u;
constexpr size_t kSdpTotalBytes   = kSdpHeaderBytes + kSdpPayloadBytes;

constexpr uint8_t kSdpTypeDpVsc          = 0x07u;
constexpr uint8_t kSdpTypeDpAdaptiveSync = 0x22u;
constexpr uint8_t kSdpTypeHdmiEmp        = 0x7Fu;
constexpr uint8_t kSdpTypeVendorSpecific = 0x81u;
constexpr uint8_t kSdpTypeAvi            = 0x82u;
constexpr uint8_t kSdpTypeSpd            = 0x83u;
constexpr uint8_t kSdpTypeHdrDrm         = 0x87u;

struct SdpPacketRecord {
    bool    valid      { false };
    uint8_t packetType { 0u };
    uint8_t payloadLen { 0u };
    uint8_t reserved0  { 0u };
    uint8_t bytes[kSdpTotalBytes] {};
};

constexpr bool sdp_packet_type_allowed(uint8_t hb1) {
    switch (hb1) {
    case kSdpTypeDpVsc:
    case kSdpTypeDpAdaptiveSync:
    case kSdpTypeHdmiEmp:
    case kSdpTypeVendorSpecific:
    case kSdpTypeAvi:
    case kSdpTypeSpd:
    case kSdpTypeHdrDrm:
        return true;
    default:
        return false;
    }
}

inline bool validate_sdp_packet(const uint8_t *raw, size_t len, SdpPacketRecord *out) {
    if (!raw || !out || len < kSdpHeaderBytes || len > kSdpTotalBytes) return false;
    const uint8_t hb1 = raw[1];
    if (!sdp_packet_type_allowed(hb1)) return false;
    // Reject all-zero header packets.
    if ((raw[0] | raw[1] | raw[2] | raw[3]) == 0u) return false;
    SdpPacketRecord rec {};
    rec.valid      = true;
    rec.packetType = hb1;
    rec.payloadLen = static_cast<uint8_t>(len - kSdpHeaderBytes);
    for (size_t i = 0u; i < len; ++i) {
        rec.bytes[i] = raw[i];
    }
    *out = rec;
    return true;
}

constexpr uint64_t encode_dsdp_attr_value(bool valid, uint8_t lastType, uint32_t ingestCount) {
    return (valid ? 1ull : 0ull) |
           (static_cast<uint64_t>(lastType) << 8u) |
           ((static_cast<uint64_t>(ingestCount) & 0xFFFFull) << 16u);
}

// ---- Strictly Additive VRR ('vrrs'/'fsrt'), Pipe ('txni'), & Triage ('tgst') ----
constexpr uint32_t kVrrsBitSupported   = (1u << 0);
constexpr uint32_t kVrrsBitOsEnabled   = (1u << 1);
constexpr uint32_t kVrrsBitActive      = (1u << 2);
constexpr uint32_t kVrrsBitFams2Armed  = (1u << 3);

constexpr uint64_t encode_vrrs_state(bool gateEnabled, bool capsValid, bool supported,
                                     bool osEnabled, bool active, bool fams2Armed) {
    const bool sup = gateEnabled && capsValid && supported;
    uint64_t bits = 0ull;
    if (sup) bits |= kVrrsBitSupported;
    if (sup && osEnabled) bits |= kVrrsBitOsEnabled;
    if (sup && active) bits |= kVrrsBitActive;
    if (fams2Armed) bits |= kVrrsBitFams2Armed;
    return bits;
}

constexpr uint64_t encode_fsrt_rate_info(uint32_t minHz, uint32_t maxHz,
                                         uint32_t nominalHz, bool active) {
    const uint64_t lo  = (minHz > 0xFFFFu) ? 0xFFFFull : static_cast<uint64_t>(minHz);
    const uint64_t hi  = (maxHz > 0xFFFFu) ? 0xFFFFull : static_cast<uint64_t>(maxHz);
    const uint64_t nom = (nominalHz > 0xFFFFu) ? 0xFFFFull : static_cast<uint64_t>(nominalHz);
    return lo | (hi << 16u) | (nom << 32u) | (active ? (1ull << 48u) : 0ull);
}

constexpr uint32_t fsrt_min_hz(uint64_t v)     { return static_cast<uint32_t>(v & 0xFFFFull); }
constexpr uint32_t fsrt_max_hz(uint64_t v)     { return static_cast<uint32_t>((v >> 16u) & 0xFFFFull); }
constexpr uint32_t fsrt_nominal_hz(uint64_t v) { return static_cast<uint32_t>((v >> 32u) & 0xFFFFull); }
constexpr bool     fsrt_active(uint64_t v)     { return ((v >> 48u) & 1ull) != 0ull; }

constexpr uint64_t encode_txni_info(uint32_t otg, uint32_t depth, bool connected,
                                    bool dpmsBlanked, bool wsaaDefer, bool hdrActive,
                                    bool vrrActive, bool dscOn, bool odmCombined,
                                    bool pipeArmed, uint64_t modeGeneration = 0ull) {
    uint64_t v = static_cast<uint64_t>(otg & 0xFu) |
                 (static_cast<uint64_t>(depth & 0xFu) << 4u);
    if (connected)   v |= (1ull << 8u);
    if (dpmsBlanked) v |= (1ull << 9u);
    if (wsaaDefer)   v |= (1ull << 10u);
    if (hdrActive)   v |= (1ull << 11u);
    if (vrrActive)   v |= (1ull << 12u);
    if (dscOn)       v |= (1ull << 13u);
    if (odmCombined) v |= (1ull << 14u);
    if (pipeArmed)   v |= (1ull << 15u);
    v |= ((modeGeneration & 0xFFFFull) << 16u);
    return v;
}

constexpr uint32_t kTriageDataVersion     = 1u;
constexpr uint32_t kTriageFlagConnected   = (1u << 0);
constexpr uint32_t kTriageFlagDpmsBlanked = (1u << 1);
constexpr uint32_t kTriageFlagHdrActive   = (1u << 2);
constexpr uint32_t kTriageFlagVrrActive   = (1u << 3);
constexpr uint32_t kTriageFlagDscOn       = (1u << 4);
constexpr uint32_t kTriageFlagOdmCombined = (1u << 5);
constexpr uint32_t kTriageFlagFams2Live   = (1u << 6);
constexpr uint32_t kTriageFlagWsaaDefer   = (1u << 7);
constexpr uint32_t kTriageFlagPipeArmed   = (1u << 8);
constexpr uint32_t kTriageFlagBootConsole = (1u << 9);
constexpr uint32_t kTriageFlagDarkWake    = (1u << 10);
constexpr uint32_t kTriageFlagStopping    = (1u << 11);

struct PrimaryFbTriageData {
    uint32_t version         { kTriageDataVersion };
    uint32_t gpuIndex        { 0xFFFFFFFFu };
    uint32_t activeOtg       { 0u };
    uint32_t partnerPipe     { 0xFFFFFFFFu };
    uint32_t powerState      { 0u };
    uint32_t connPower       { 0u };
    uint32_t wsaaState       { 0u };
    uint32_t currentMode     { 0u };
    int32_t  currentDepth    { 0 };
    uint32_t transform       { 0u };
    uint32_t vblPeriodUs     { 0u };
    uint32_t activePixClkKhz { 0u };
    uint32_t flags           { 0u };
    uint32_t hibernateState  { 0u };
    uint32_t sdpCount        { 0u };
    uint32_t lastSdpType     { 0u };
    uint64_t modeGeneration  { 0ull };
    uint64_t vblCount        { 0ull };
    uint64_t lastVblNs       { 0ull };
};

static_assert(sizeof(PrimaryFbTriageData) == 88u, "PrimaryFbTriageData layout drift");

constexpr uint32_t kVrrStampInfoVersion  = 1u;
constexpr uint32_t kVrrStampFlagSupported = (1u << 0);
constexpr uint32_t kVrrStampFlagOsEnabled = (1u << 1);
constexpr uint32_t kVrrStampFlagActive    = (1u << 2);
constexpr uint32_t kVrrStampFlagVblArmed  = (1u << 3);

struct VrrStampInfo {
    uint32_t version        { kVrrStampInfoVersion };
    uint32_t activeOtg      { 0u };
    uint32_t flags          { 0u };
    uint32_t minHz          { 0u };
    uint32_t maxHz          { 0u };
    uint32_t nominalHz      { 0u };
    uint32_t vblPeriodUs    { 0u };
    uint32_t reserved0      { 0u };
    uint64_t vblCount       { 0ull };
    uint64_t lastVblNs      { 0ull };
    uint64_t modeGeneration { 0ull };
};

static_assert(sizeof(VrrStampInfo) == 56u, "VrrStampInfo layout drift");

constexpr uint64_t encode_triage_state_word(const PrimaryFbTriageData &d) {
    return (static_cast<uint64_t>(d.activeOtg & 0xFu)) |
           (static_cast<uint64_t>(d.powerState & 0x3u) << 4u) |
           (static_cast<uint64_t>(d.wsaaState & 0x1Fu) << 6u) |
           (static_cast<uint64_t>(d.flags & 0xFFFFu) << 16u);
}

namespace detail {

inline void append_str(char *buf, size_t cap, size_t &pos, const char *s) {
    if (!buf || cap == 0u || !s) return;
    while (*s != '\0' && pos + 1u < cap) {
        buf[pos++] = *s++;
    }
    buf[pos] = '\0';
}

inline void append_u64_dec(char *buf, size_t cap, size_t &pos, uint64_t val) {
    char tmp[24] {};
    size_t n = 0u;
    do {
        tmp[n++] = static_cast<char>('0' + (val % 10ull));
        val /= 10ull;
    } while (val != 0ull && n < sizeof(tmp));
    while (n > 0u && pos + 1u < cap) {
        buf[pos++] = tmp[--n];
    }
    if (buf && cap > 0u) buf[pos] = '\0';
}

inline void append_u32_hex(char *buf, size_t cap, size_t &pos, uint32_t val) {
    static constexpr char kHex[] = "0123456789abcdef";
    append_str(buf, cap, pos, "0x");
    char tmp[8] {};
    size_t n = 0u;
    do {
        tmp[n++] = kHex[val & 0xFu];
        val >>= 4u;
    } while (val != 0u && n < sizeof(tmp));
    while (n > 0u && pos + 1u < cap) {
        buf[pos++] = tmp[--n];
    }
    if (buf && cap > 0u) buf[pos] = '\0';
}

}  // namespace detail

inline size_t format_triage_summary(const PrimaryFbTriageData &d, char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0u;
    size_t pos = 0u;
    buf[0] = '\0';
    detail::append_str(buf, cap, pos, "otg=");
    detail::append_u64_dec(buf, cap, pos, d.activeOtg);
    detail::append_str(buf, cap, pos, " pwr=");
    detail::append_u64_dec(buf, cap, pos, d.powerState);
    detail::append_str(buf, cap, pos, " wsaa=");
    detail::append_u32_hex(buf, cap, pos, d.wsaaState);
    detail::append_str(buf, cap, pos, " mode=");
    detail::append_u32_hex(buf, cap, pos, d.currentMode);
    detail::append_str(buf, cap, pos, " d=");
    detail::append_u64_dec(buf, cap, pos, (d.currentDepth >= 0) ? static_cast<uint64_t>(d.currentDepth) : 0ull);
    detail::append_str(buf, cap, pos, " flg=");
    detail::append_u32_hex(buf, cap, pos, d.flags);
    detail::append_str(buf, cap, pos, " vbl=");
    detail::append_u64_dec(buf, cap, pos, d.vblCount);
    detail::append_str(buf, cap, pos, " gen=");
    detail::append_u64_dec(buf, cap, pos, d.modeGeneration);
    return pos;
}

}  // namespace rdna4fbprimary
