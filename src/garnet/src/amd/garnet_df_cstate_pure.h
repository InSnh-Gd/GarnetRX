// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Refcounted DF C-state disallow gate shared across VCN and DCN display paths.
// All transitions assume external serialization (SmuSeq in the kernel driver).
#pragma once

#include <stdint.h>

namespace rdna4dfcstate {

enum class Client : uint32_t {
    Vcn              = 1u << 0,
    SecondaryDisplay = 1u << 1,
};

enum class Action : uint8_t {
    None     = 0,
    Disallow = 1,
    Allow    = 2,
};

struct State {
    uint32_t clientMask     = 0u;
    uint32_t scopedCount    = 0u;
    bool     hwDisallowed   = false;
    uint32_t underflowCount = 0u;

    bool want_disallowed() const {
        return clientMask != 0u || scopedCount != 0u;
    }

    Action acquire_scoped() {
        ++scopedCount;
        return hwDisallowed ? Action::None : Action::Disallow;
    }

    void rollback_acquire_scoped() {
        if (scopedCount > 0u) {
            --scopedCount;
        }
    }

    Action release_scoped() {
        if (scopedCount == 0u) {
            ++underflowCount;
            return Action::None;
        }
        --scopedCount;
        if (!want_disallowed() && hwDisallowed) {
            return Action::Allow;
        }
        return Action::None;
    }

    Action set_client(Client c, bool hold) {
        const uint32_t bit = static_cast<uint32_t>(c);
        if (hold) {
            clientMask |= bit;
            return hwDisallowed ? Action::None : Action::Disallow;
        }
        clientMask &= ~bit;
        if (!want_disallowed() && hwDisallowed) {
            return Action::Allow;
        }
        return Action::None;
    }

    void commit_disallow() {
        hwDisallowed = true;
    }

    void commit_allow() {
        hwDisallowed = false;
    }

    // SMU POR/Mode-1 reset restores firmware default (DF C-state allowed) while
    // logical client holds remain tracked until explicitly released or reapplied.
    void on_hw_reset() {
        hwDisallowed = false;
    }

    Action reapply_after_s3_resume() {
        hwDisallowed = false;
        return want_disallowed() ? Action::Disallow : Action::None;
    }

    void reset_all() {
        clientMask   = 0u;
        scopedCount  = 0u;
        hwDisallowed = false;
    }
};

} // namespace rdna4dfcstate
