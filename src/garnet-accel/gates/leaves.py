# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Manifest of all 15 GarnetAccel leaf subclasses, overrides, and trampolines."""

from __future__ import annotations

import os

OSDEFINE_SLOTS: list[int] = [0, 1, 7]

FB_PURE: list[int] = [309, 312, 313, 314, 315, 316, 317, 318]
FB_EXTRA: list[int] = [96, 184, 185, 271, 273, 310, 311, 319, 322, 323, 324, 325, 326, 327, 328, 329, 330, 331, 332, 334, 335, 344, 345, 346, 347, 348]

# Hand-implemented non-pure overrides on classes that also use generated trampolines.
HAND: dict[str, list[int]] = {
    "GarnetEventMachine": [35],
    "GarnetVidMemory": [18, 44],
    "GarnetResource": [18, 40, 46, 47],
    "GarnetDisplayPipe": [277, 295],
}

# (leaf_class, parent_class, non_pure_non_tramp_extra_override_slots)
LEAVES: list[tuple[str, str, list[int]]] = [
    ("GarnetAccelerator", "IOGraphicsAccelerator2", [18, 183, 184, 238, 239, 309, 315, 316, 322, 329, 336, 347, 348]),
    ("GarnetEventMachine", "IOAccelEventMachineFast2", [35]),
    ("GarnetTask", "IOAccelTask", []),
    ("GarnetDisplayMachine", "IOAccelDisplayMachine", []),
    ("GarnetSysMemory", "IOAccelSysMemory", []),
    ("GarnetMemoryMap", "IOAccelMemoryMap", [18]),
    ("GarnetVidMemory", "IOAccelVidMemory", [18, 44]),
    ("GarnetResource", "IOAccelResource2", [18, 40, 46, 47]),
    ("Garnet2DContext", "IOAccel2DContext2", []),
    ("GarnetSharedUserClient", "IOAccelSharedUserClient2", []),
    ("GarnetCommandQueue", "IOAccelCommandQueue", []),
    ("GarnetDisplayPipe", "IOAccelDisplayPipe", [277, 295]),
    ("GarnetStatistics", "IOAccelStatistics2", [36, 39, 40, 41]),
    ("IOAccelGarnetSubmitter", "IOAccelSubmitter2", [18, 95, 184, 185, 266, 286, 292]),
    ("GarnetFramebuffer", "IOFramebuffer", list(FB_EXTRA)),
]

# leaf -> (GARNET_VC_* constant name, {slot_index: fallback_mode}, hook_channel)
# hook_channel is "vhook" (default) or "disp" (disp_hook).
TRAMP: dict[str, tuple[str, dict[int, str], str]] = {
    "GarnetEventMachine": (
        "GARNET_VC_EVENTMACHINE",
        {
            68: "base",
            72: "zero",
            73: "zero",
            84: "zero",
            85: "zero",
            86: "1",
            87: "zero",
        },
        "vhook",
    ),
    "GarnetVidMemory": (
        "GARNET_VC_VIDMEMORY",
        {
            43: "zero",
            61: "zero",
            62: "zero",
        },
        "vhook",
    ),
    "GarnetResource": (
        "GARNET_VC_RESOURCE",
        {
            55: "base",
            57: "base",
            58: "zero",
            60: "zero",
            61: "zero",
            62: "zero",
            63: "zero",
            64: "zero",
            65: "zero",
        },
        "vhook",
    ),
    "Garnet2DContext": (
        "GARNET_VC_CTX2D",
        {
            360: "zero",
            361: "zero",
        },
        "vhook",
    ),
    "GarnetSharedUserClient": (
        "GARNET_VC_SHAREDUC",
        {
            266: "base",
        },
        "vhook",
    ),
    "GarnetCommandQueue": (
        "GARNET_VC_CMDQUEUE",
        {
            300: "base",
            301: "base",
            302: "base",
            303: "base",
            305: "base",
            316: "base",
            321: "base",
            326: "base",
            335: "base",
            336: "base",
        },
        "vhook",
    ),
    "GarnetDisplayPipe": (
        "GARNET_VC_DISPLAYPIPE",
        {
            267: "base",
            276: "base",
            278: "base",
            279: "base",
        },
        "disp",
    ),
}

EXPECT_CLASSES: int = len(LEAVES)
NEGATIVE_CLASS: str = "GarnetDisplayPipe"
FB_LEAF: str = "GarnetFramebuffer"


def expected_slots(classes_map: dict) -> int:
    """Return GARNET_EXPECT_SLOTS override if set, else sum nslots across LEAVES."""
    raw = os.environ.get("GARNET_EXPECT_SLOTS", "").strip()
    if raw:
        val = int(raw)
        if val <= 0:
            raise ValueError(f"GARNET_EXPECT_SLOTS must be positive, got {val}")
        return val
    return sum(int(classes_map[parent]["nslots"]) for _, parent, _ in LEAVES)
