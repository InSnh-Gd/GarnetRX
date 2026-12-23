// SPDX-License-Identifier: MIT
#include "native/gm_native_inline_sampler.h"

#include <cassert>
#include <cstdio>
#include <limits>

int main() {
    using namespace gm::native;
    gm::air::GmAirInlineSamplerInfo air;
    air.address_s = air.address_t = air.address_r = 1;
    air.min_filter = air.mag_filter = 1;
    air.compare_func = 8;
    air.unnormalized_coords = 1;
    air.lod_max = 65504;
    NativeSamplerDesc desc;
    assert(decode_inline_sampler(air, desc));
    assert(!desc.normalized_coords && !desc.compare_enable);
    assert(desc.s_address_mode == SamplerAddressMode::ClampToEdge);
    assert(desc.min_filter == SamplerMinMagFilter::Linear && desc.mag_filter == SamplerMinMagFilter::Linear);
    air.unnormalized_coords = 0;
    air.address_s = 0;
    air.address_t = 2;
    air.address_r = 3;
    assert(decode_inline_sampler(air, desc));
    assert(desc.normalized_coords && desc.s_address_mode == SamplerAddressMode::ClampToBorderColor);
    assert(desc.border_color == SamplerBorderColor::TransparentBlack);
    assert(desc.t_address_mode == SamplerAddressMode::Repeat && desc.r_address_mode == SamplerAddressMode::MirrorRepeat);
    /* metal::compare_func is not numbered like MTLCompareFunction. */
    const CompareFunction expected[] = {CompareFunction::Never,   CompareFunction::Less,
                                        CompareFunction::LessEqual, CompareFunction::Greater,
                                        CompareFunction::GreaterEqual, CompareFunction::Equal,
                                        CompareFunction::NotEqual, CompareFunction::Always};
    for (uint32_t value = 1; value <= 7; ++value) {
        air.compare_func = value;
        assert(decode_inline_sampler(air, desc) && desc.compare_enable);
        assert(desc.compare_function == expected[value]);
    }
    air.compare_func = 8;
    air.lod_bias = 2.0f;
    air.reduction_mode = 2;
    assert(decode_inline_sampler(air, desc));
    assert(desc.lod_bias == 2.0f && desc.reduction_mode == SamplerReductionMode::Maximum);
    air.reduction_mode = 3;
    assert(!decode_inline_sampler(air, desc));
    air.reduction_mode = 0;
    air.address_s = 7;
    assert(!decode_inline_sampler(air, desc));
    air.address_s = 1;
    air.lod_max = std::numeric_limits<float>::quiet_NaN();
    assert(!decode_inline_sampler(air, desc));
    std::puts("PASS inline sampler coordinate, address, filter and invalid metadata");
}
