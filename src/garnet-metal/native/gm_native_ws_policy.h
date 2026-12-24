/* Which optional features of the native backend WindowServer gets. */
#pragma once

#include <cstdint>

namespace gm::native {

enum class WsFeature : uint8_t {
    Tessellation,
    Mesh,
    MeshObject,
    Tile,
    VisibleFunctionTables,
    DynamicLibraries,
    BinaryArchives,
    HostImport,
    DiskCache,
    AsyncRender,
    CommitHold,
    IoSurfaceZeroCopy,
};

/* A feature stays off in WindowServer only for a stated hazard to what reaches the display. */
constexpr bool ws_feature_allowed(WsFeature feature) {
    switch (feature) {
    /* Command buffers there must not report completion, and shared surfaces must not be flipped,
     * before the display path has the pixels. That ordering is not yet verified on this backend. */
    case WsFeature::AsyncRender:
    case WsFeature::CommitHold:
    case WsFeature::IoSurfaceZeroCopy:
        return false;
    /* HostImport is part of the API contract: without it newBufferWithBytesNoCopy: returns a copy
     * that neither side's later writes reach. The rest are features a client asks for by name, or a
     * cache that is keyed by driver build and checked on every read. */
    case WsFeature::Tessellation:
    case WsFeature::Mesh:
    case WsFeature::MeshObject:
    case WsFeature::Tile:
    case WsFeature::VisibleFunctionTables:
    case WsFeature::DynamicLibraries:
    case WsFeature::BinaryArchives:
    case WsFeature::HostImport:
    case WsFeature::DiskCache:
        return true;
    }
    return false;
}

constexpr bool ws_refuses(bool is_windowserver, WsFeature feature) {
    return is_windowserver && !ws_feature_allowed(feature);
}

} // namespace gm::native
