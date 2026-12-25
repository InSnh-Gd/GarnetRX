/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_airr_reflection.h - Pure C++ bounds-checked AIRR FlatBuffer
 * signature decoder for stitchable/CIKernel function reflection fallback
 * (pointers 0x1015/0x1016, recursive structs 0x101c/0x101b, arrays 0x1018,
 * textures 0x2002..0x200f, samplers 0x2012, void 0x1001/omitted).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_AIRR_REFLECTION_H
#define GARNET_METAL_NATIVE_GM_NATIVE_AIRR_REFLECTION_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace gm::native::mtl {

inline constexpr uint32_t kAirrMtlDataTypeNone    = 0u;
inline constexpr uint32_t kAirrMtlDataTypeStruct  = 1u;
inline constexpr uint32_t kAirrMtlDataTypeArray   = 2u;
inline constexpr uint32_t kAirrMtlDataTypeFloat   = 3u;
inline constexpr uint32_t kAirrMtlDataTypeFloat2x2 = 7u;
inline constexpr uint32_t kAirrMtlDataTypeHalf    = 16u;
inline constexpr uint32_t kAirrMtlDataTypeHalf2x2 = 20u;
inline constexpr uint32_t kAirrMtlDataTypeInt     = 29u;
inline constexpr uint32_t kAirrMtlDataTypeUInt    = 33u;
inline constexpr uint32_t kAirrMtlDataTypeShort   = 37u;
inline constexpr uint32_t kAirrMtlDataTypeUShort  = 41u;
inline constexpr uint32_t kAirrMtlDataTypeChar    = 45u;
inline constexpr uint32_t kAirrMtlDataTypeUChar   = 49u;
inline constexpr uint32_t kAirrMtlDataTypeBool    = 53u;
inline constexpr uint32_t kAirrMtlDataTypeTexture = 58u;
inline constexpr uint32_t kAirrMtlDataTypeSampler = 59u;
inline constexpr uint32_t kAirrMtlDataTypePointer = 60u;
inline constexpr uint32_t kAirrMtlDataTypeVoid    = 61u;
inline constexpr uint32_t kAirrMtlDataTypeLong    = 81u;
inline constexpr uint32_t kAirrMtlDataTypeULong   = 85u;

inline constexpr uint32_t kAirrBindTypeTexture    = 2u;
inline constexpr uint32_t kAirrBindTypeSampler    = 3u;
inline constexpr uint32_t kAirrBindTypeValue      = 18u;
inline constexpr uint32_t kAirrBindTypePointer    = 28u;
inline constexpr uint32_t kAirrBindTypeStruct     = 29u;

struct AirrTypeDesc;

struct AirrStructMemberDesc {
    std::string name;
    uint32_t offset = 0u;
    std::shared_ptr<AirrTypeDesc> type;
};

struct AirrTypeDesc {
    enum class Kind : uint8_t {
        Primitive = 0,
        Struct,
        Pointer,
        Array,
        Texture,
        Sampler,
        Void,
    };
    Kind kind = Kind::Primitive;
    uint32_t data_type = kAirrMtlDataTypeNone;
    uint32_t size = 0u;
    uint32_t align = 0u;
    std::string struct_name;
    std::vector<AirrStructMemberDesc> members;
    std::shared_ptr<AirrTypeDesc> elem_type;
    uint32_t array_length = 0u;
    uint32_t array_stride = 0u;
    uint32_t tex_type = 0u;      /* MTLTextureType */
    uint32_t tex_data_type = 0u; /* MTLDataType */
    uint32_t tex_access = 0u;    /* MTLBindingAccess: 0=ReadOnly, 1=ReadWrite, 2=WriteOnly */
    bool tex_is_depth = false;
};

struct AirrParamDesc {
    std::string name;
    uint32_t binding_type = kAirrBindTypeValue;
    uint32_t access = 0u;
    std::shared_ptr<AirrTypeDesc> type;
};

struct AirrFunctionSignature {
    std::shared_ptr<AirrTypeDesc> return_type;
    std::vector<AirrParamDesc> params;
};

inline bool parse_airr_function_signature(const uint8_t *buf,
                                          size_t len,
                                          const std::string &func_name,
                                          AirrFunctionSignature &out) {
    out = {};
    if (!buf || len < 16u || std::memcmp(buf + 4, "AIRR", 4) != 0)
        return false;

    auto rdU16 = [&](size_t o, uint16_t &v) -> bool {
        if (o > len || len - o < 2u) return false;
        v = static_cast<uint16_t>(buf[o] | (static_cast<uint16_t>(buf[o + 1u]) << 8));
        return true;
    };
    auto rdU32 = [&](size_t o, uint32_t &v) -> bool {
        if (o > len || len - o < 4u) return false;
        v = static_cast<uint32_t>(buf[o]) |
            (static_cast<uint32_t>(buf[o + 1u]) << 8) |
            (static_cast<uint32_t>(buf[o + 2u]) << 16) |
            (static_cast<uint32_t>(buf[o + 3u]) << 24);
        return true;
    };
    auto fieldOff = [&](size_t tbl, uint32_t fi, size_t &out_off) -> bool {
        uint32_t soff_u = 0u;
        if (!rdU32(tbl, soff_u)) return false;
        const int32_t soff = static_cast<int32_t>(soff_u);
        const int64_t vto = static_cast<int64_t>(tbl) - soff;
        if (vto < 0 || static_cast<uint64_t>(vto) > len) return false;
        const size_t vt = static_cast<size_t>(vto);
        uint16_t vlen = 0u, tlen = 0u;
        if (!rdU16(vt, vlen) || !rdU16(vt + 2u, tlen)) return false;
        if (vlen < 4u || vlen > 1024u || vlen > len - vt || tlen > len - tbl) return false;
        const size_t fe = 4u + 2u * static_cast<size_t>(fi);
        if (fe + 2u > vlen) return false;
        uint16_t rel = 0u;
        if (!rdU16(vt + fe, rel) || rel == 0u || rel >= tlen || tbl + rel > len) return false;
        out_off = tbl + rel;
        return true;
    };
    auto rdStr = [&](size_t field_loc, std::string &s) -> bool {
        uint32_t rel = 0u;
        if (!rdU32(field_loc, rel) || rel == 0u || rel > len - field_loc) return false;
        const size_t t = field_loc + rel;
        uint32_t n = 0u;
        if (!rdU32(t, n) || n > 4096u || n > len - t - 4u) return false;
        s.assign(reinterpret_cast<const char *>(buf + t + 4u), n);
        return true;
    };

    uint32_t root = 0u;
    if (!rdU32(0u, root) || root >= len) return false;
    size_t nodes_f = 0u, vis_f = 0u;
    uint32_t nodes_rel = 0u, vis_rel = 0u;
    if (!fieldOff(root, 1u, nodes_f) || !rdU32(nodes_f, nodes_rel) || nodes_rel > len - nodes_f)
        return false;
    const size_t nodes_vec = nodes_f + nodes_rel;
    uint32_t n_nodes = 0u;
    if (!rdU32(nodes_vec, n_nodes) || n_nodes == 0u || n_nodes > 16384u ||
        static_cast<size_t>(n_nodes) * 4u > len - (nodes_vec + 4u)) {
        return false;
    }

    struct RawNode {
        uint16_t utype = 0u;
        size_t sub = 0u;
        bool has_sub = false;
    };
    std::vector<RawNode> nodes(n_nodes);
    for (uint32_t i = 0u; i < n_nodes; ++i) {
        const size_t elem_loc = nodes_vec + 4u + static_cast<size_t>(i) * 4u;
        uint32_t rel = 0u;
        if (!rdU32(elem_loc, rel) || rel == 0u || rel > len - elem_loc) return false;
        const size_t nd = elem_loc + rel;
        size_t tf = 0u, pf = 0u;
        uint32_t ut_u32 = 0u;
        if (fieldOff(nd, 0u, tf)) {
            uint16_t ut16 = 0u;
            if (tf < len) {
                /* AIRR encodes node type either as u8 (tag) or u16 (0x1000/0x2000 union id). */
                if (len - tf >= 2u && rdU16(tf, ut16) && (ut16 >= 0x1000u)) {
                    nodes[i].utype = ut16;
                } else {
                    nodes[i].utype = static_cast<uint16_t>(buf[tf]);
                }
            }
            (void)ut_u32;
        }
        uint32_t prel = 0u;
        if (fieldOff(nd, 1u, pf) && rdU32(pf, prel) && prel != 0u && prel <= len - pf) {
            nodes[i].sub = pf + prel;
            nodes[i].has_sub = true;
        }
    }

    if (!fieldOff(root, 6u, vis_f) || !rdU32(vis_f, vis_rel) || vis_rel > len - vis_f)
        return false;
    const size_t vis_vec = vis_f + vis_rel;
    uint32_t n_vis = 0u;
    if (!rdU32(vis_vec, n_vis) || n_vis == 0u ||
        static_cast<size_t>(n_vis) * 4u > len - (vis_vec + 4u)) {
        return false;
    }

    size_t sig_tbl = 0u;
    for (uint32_t i = 0u; i < n_vis; ++i) {
        uint32_t vid = 0u;
        if (!rdU32(vis_vec + 4u + static_cast<size_t>(i) * 4u, vid) || vid >= n_nodes) continue;
        if (!nodes[vid].has_sub) continue;
        size_t nf = 0u, sf = 0u;
        std::string nm;
        if (!fieldOff(nodes[vid].sub, 0u, nf) || !rdStr(nf, nm)) continue;
        if (!func_name.empty() && nm != func_name) continue;
        uint32_t srel = 0u;
        if (!fieldOff(nodes[vid].sub, 1u, sf) || !rdU32(sf, srel) || srel == 0u || srel > len - sf)
            return false;
        sig_tbl = sf + srel;
        break;
    }
    if (sig_tbl == 0u) return false;

    auto scalarBase = [](uint16_t ut) -> uint32_t {
        switch (ut) {
        case 0x1002: return kAirrMtlDataTypeBool;
        case 0x1003: return kAirrMtlDataTypeChar;
        case 0x1004: return kAirrMtlDataTypeUChar;
        case 0x1005: return kAirrMtlDataTypeShort;
        case 0x1006: return kAirrMtlDataTypeUShort;
        case 0x1007: return kAirrMtlDataTypeInt;
        case 0x1008: return kAirrMtlDataTypeUInt;
        case 0x1009: return kAirrMtlDataTypeLong;
        case 0x100a: return kAirrMtlDataTypeULong;
        case 0x100d: return kAirrMtlDataTypeHalf;
        case 0x100e: return kAirrMtlDataTypeFloat;
        default:     return kAirrMtlDataTypeNone;
        }
    };
    auto scalarSizeAlign = [](uint16_t ut) -> uint32_t {
        switch (ut) {
        case 0x1002: case 0x1003: case 0x1004: return 1u;
        case 0x1005: case 0x1006: case 0x100d: return 2u;
        case 0x1007: case 0x1008: case 0x100e: return 4u;
        case 0x1009: case 0x100a: return 8u;
        default: return 0u;
        }
    };
    auto typeSizeAlign = [&](uint32_t tidx, uint32_t &out_sz, uint32_t &out_al) {
        out_sz = 0u;
        out_al = 0u;
        if (tidx >= n_nodes) return;
        const RawNode &nd = nodes[tidx];
        if (nd.has_sub) {
            size_t f0 = 0u, f1 = 0u;
            if (fieldOff(nd.sub, 0u, f0)) (void)rdU32(f0, out_sz);
            if (fieldOff(nd.sub, 1u, f1)) (void)rdU32(f1, out_al);
        }
        if (out_sz == 0u || out_al == 0u) {
            const uint32_t s = scalarSizeAlign(nd.utype);
            if (out_sz == 0u) out_sz = s;
            if (out_al == 0u) out_al = s;
        }
    };
    auto decodeTexType = [](uint16_t ut, uint32_t &out_tt, bool &out_depth) -> bool {
        out_depth = false;
        switch (ut) {
        case 0x2002: out_tt = 0u; return true; /* 1D */
        case 0x2003: out_tt = 1u; return true; /* 1DArray */
        case 0x2004: out_tt = 2u; return true; /* 2D */
        case 0x2005: out_tt = 3u; return true; /* 2DArray */
        case 0x2006: out_tt = 7u; return true; /* 3D */
        case 0x2007: out_tt = 5u; return true; /* Cube */
        case 0x2008: out_tt = 6u; return true; /* CubeArray */
        case 0x2009: out_tt = 4u; return true; /* 2DMultisample */
        case 0x200a: out_tt = 9u; return true; /* TextureBuffer */
        case 0x200b: out_tt = 8u; return true; /* 2DMultisampleArray */
        case 0x200c: out_tt = 2u; out_depth = true; return true;
        case 0x200d: out_tt = 3u; out_depth = true; return true;
        case 0x200e: out_tt = 5u; out_depth = true; return true;
        case 0x200f: out_tt = 6u; out_depth = true; return true;
        default: return false;
        }
    };

    auto decodeType = [&](auto &self, uint32_t tidx, uint32_t depth) -> std::shared_ptr<AirrTypeDesc> {
        if (tidx >= n_nodes || depth >= 16u) return nullptr;
        const RawNode &nd = nodes[tidx];
        auto d = std::make_shared<AirrTypeDesc>();
        typeSizeAlign(tidx, d->size, d->align);

        if (nd.utype == 0x101c && nd.has_sub) {
            d->kind = AirrTypeDesc::Kind::Struct;
            d->data_type = kAirrMtlDataTypeStruct;
            size_t nf = 0u, mf = 0u;
            if (fieldOff(nd.sub, 3u, nf)) (void)rdStr(nf, d->struct_name);
            uint32_t mrel = 0u;
            if (fieldOff(nd.sub, 4u, mf) && rdU32(mf, mrel) && mrel <= len - mf) {
                const size_t mvec = mf + mrel;
                uint32_t mcnt = 0u;
                if (rdU32(mvec, mcnt) && mcnt <= 256u &&
                    static_cast<size_t>(mcnt) * 4u <= len - (mvec + 4u)) {
                    d->members.reserve(mcnt);
                    for (uint32_t mi = 0u; mi < mcnt; ++mi) {
                        uint32_t midx = 0u;
                        if (!rdU32(mvec + 4u + static_cast<size_t>(mi) * 4u, midx) || midx >= n_nodes)
                            continue;
                        const RawNode &mnd = nodes[midx];
                        if (mnd.utype != 0x101b || !mnd.has_sub) continue;
                        AirrStructMemberDesc mem{};
                        size_t off_f = 0u, ty_f = 0u, nm_f = 0u;
                        uint32_t mty = 0u;
                        if (fieldOff(mnd.sub, 0u, off_f)) (void)rdU32(off_f, mem.offset);
                        if (fieldOff(mnd.sub, 3u, nm_f)) (void)rdStr(nm_f, mem.name);
                        if (fieldOff(mnd.sub, 2u, ty_f) && rdU32(ty_f, mty)) {
                            mem.type = self(self, mty, depth + 1u);
                        }
                        d->members.push_back(std::move(mem));
                    }
                }
            }
            return d;
        }
        if ((nd.utype == 0x1015 || nd.utype == 0x1016) && nd.has_sub) {
            size_t pf = 0u;
            uint32_t pidx = 0u;
            if (fieldOff(nd.sub, 3u, pf) && rdU32(pf, pidx) && pidx < n_nodes) {
                d->kind = AirrTypeDesc::Kind::Pointer;
                d->data_type = kAirrMtlDataTypePointer;
                d->elem_type = self(self, pidx, depth + 1u);
                typeSizeAlign(pidx, d->size, d->align);
                return d;
            }
        }
        if (nd.utype == 0x1018 && nd.has_sub) {
            size_t ef = 0u, lf = 0u;
            uint32_t eidx = 0u, alen = 0u;
            if (fieldOff(nd.sub, 3u, ef) && fieldOff(nd.sub, 4u, lf) &&
                rdU32(ef, eidx) && rdU32(lf, alen) && eidx < n_nodes) {
                d->kind = AirrTypeDesc::Kind::Array;
                d->data_type = kAirrMtlDataTypeArray;
                d->array_length = alen;
                d->array_stride = (alen > 0u) ? (d->size / alen) : 0u;
                d->elem_type = self(self, eidx, depth + 1u);
                return d;
            }
        }
        if (nd.utype == 0x1011 && nd.has_sub) {
            size_t ef = 0u, cf = 0u;
            uint32_t eidx = 0u, cnt = 0u;
            if (fieldOff(nd.sub, 3u, ef) && fieldOff(nd.sub, 4u, cf) &&
                rdU32(ef, eidx) && rdU32(cf, cnt) && eidx < n_nodes && cnt >= 2u && cnt <= 4u) {
                const uint32_t base = scalarBase(nodes[eidx].utype);
                if (base != kAirrMtlDataTypeNone) {
                    d->data_type = base + (cnt - 1u);
                    return d;
                }
            }
        }
        if (nd.utype == 0x1013 && nd.has_sub) {
            size_t ef = 0u, cf = 0u, rf = 0u;
            uint32_t eidx = 0u, cols = 0u, rows = 0u;
            if (fieldOff(nd.sub, 3u, ef) && fieldOff(nd.sub, 4u, cf) && fieldOff(nd.sub, 5u, rf) &&
                rdU32(ef, eidx) && rdU32(cf, cols) && rdU32(rf, rows) &&
                eidx < n_nodes && cols >= 2u && cols <= 4u && rows >= 2u && rows <= 4u) {
                const uint16_t eu = nodes[eidx].utype;
                if (eu == 0x100e) {
                    d->data_type = kAirrMtlDataTypeFloat2x2 + (cols - 2u) * 3u + (rows - 2u);
                    return d;
                }
                if (eu == 0x100d) {
                    d->data_type = kAirrMtlDataTypeHalf2x2 + (cols - 2u) * 3u + (rows - 2u);
                    return d;
                }
            }
        }
        uint32_t tt = 0u;
        bool depth_tex = false;
        if (nd.has_sub && decodeTexType(nd.utype, tt, depth_tex)) {
            d->kind = AirrTypeDesc::Kind::Texture;
            d->data_type = kAirrMtlDataTypeTexture;
            d->tex_type = tt;
            d->tex_is_depth = depth_tex;
            d->tex_data_type = kAirrMtlDataTypeFloat;
            size_t ef = 0u, ff = 0u;
            uint32_t eidx = 0u, flags = 0u;
            if (fieldOff(nd.sub, 3u, ef) && rdU32(ef, eidx) && eidx < n_nodes) {
                const uint32_t sb = scalarBase(nodes[eidx].utype);
                if (sb != kAirrMtlDataTypeNone) d->tex_data_type = sb;
            }
            if (fieldOff(nd.sub, 4u, ff) && rdU32(ff, flags)) {
                const uint32_t acc_code = flags & 0x7u;
                if (acc_code == 2u) d->tex_access = 2u;      /* WriteOnly */
                else if (acc_code == 3u) d->tex_access = 1u; /* ReadWrite */
            }
            return d;
        }
        if (nd.utype == 0x2012) {
            d->kind = AirrTypeDesc::Kind::Sampler;
            d->data_type = kAirrMtlDataTypeSampler;
            return d;
        }
        if (nd.utype == 0x1001) {
            d->kind = AirrTypeDesc::Kind::Void;
            d->data_type = kAirrMtlDataTypeVoid;
            return d;
        }
        const uint32_t base = scalarBase(nd.utype);
        if (base != kAirrMtlDataTypeNone) {
            d->data_type = base;
            return d;
        }
        return nullptr;
    };

    size_t ret_f = 0u;
    uint32_t ret_idx = 0u;
    if (fieldOff(sig_tbl, 0u, ret_f) && rdU32(ret_f, ret_idx)) {
        out.return_type = decodeType(decodeType, ret_idx, 0u);
    } else {
        auto vd = std::make_shared<AirrTypeDesc>();
        vd->kind = AirrTypeDesc::Kind::Void;
        vd->data_type = kAirrMtlDataTypeVoid;
        out.return_type = std::move(vd);
    }

    size_t params_f = 0u;
    uint32_t params_rel = 0u;
    if (fieldOff(sig_tbl, 1u, params_f) && rdU32(params_f, params_rel) && params_rel <= len - params_f) {
        const size_t pvec = params_f + params_rel;
        uint32_t pcnt = 0u;
        if (rdU32(pvec, pcnt) && pcnt <= 256u &&
            static_cast<size_t>(pcnt) * 4u <= len - (pvec + 4u)) {
            out.params.reserve(pcnt);
            for (uint32_t i = 0u; i < pcnt; ++i) {
                uint32_t pidx = 0u;
                if (!rdU32(pvec + 4u + static_cast<size_t>(i) * 4u, pidx) || pidx >= n_nodes ||
                    !nodes[pidx].has_sub) {
                    continue;
                }
                AirrParamDesc param{};
                size_t tf = 0u, nf = 0u;
                uint32_t tidx = 0u;
                if (fieldOff(nodes[pidx].sub, 1u, nf)) (void)rdStr(nf, param.name);
                if (fieldOff(nodes[pidx].sub, 0u, tf) && rdU32(tf, tidx)) {
                    param.type = decodeType(decodeType, tidx, 0u);
                }
                if (param.type) {
                    if (param.type->kind == AirrTypeDesc::Kind::Pointer) {
                        param.binding_type = kAirrBindTypePointer;
                    } else if (param.type->kind == AirrTypeDesc::Kind::Struct) {
                        param.binding_type = kAirrBindTypeStruct;
                    } else if (param.type->kind == AirrTypeDesc::Kind::Texture) {
                        param.binding_type = kAirrBindTypeTexture;
                        param.access = param.type->tex_access;
                    } else if (param.type->kind == AirrTypeDesc::Kind::Sampler) {
                        param.binding_type = kAirrBindTypeSampler;
                    } else {
                        param.binding_type = kAirrBindTypeValue;
                    }
                }
                out.params.push_back(std::move(param));
            }
        }
    }
    return out.return_type != nullptr;
}

} // namespace gm::native::mtl

#endif // GARNET_METAL_NATIVE_GM_NATIVE_AIRR_REFLECTION_H
