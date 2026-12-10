// Copyright (c) 2026 The Zcash developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php .

#include "primitives/v7_data.h"

#include "tinyformat.h"

#include <rust/ffi_guard.h>

#include <ios>

void ThrowV7CodecError(const char* context, const std::exception& e)
{
    if (auto rustError = dynamic_cast<const rust::Error*>(&e)) {
        if (IsRustPanic(*rustError)) {
            throw RustPanicError(strprintf("%s: %s", context, e.what()));
        }
    }
    throw std::ios_base::failure(strprintf("%s: %s", context, e.what()));
}

V7Data::V7Data(rust::Box<v7::Tx>&& tx) : inner(std::move(tx)), shape(inner->shape()) {}

V7Data::V7Data(const V7Data& other) : inner(other.inner->box_clone()), shape(other.shape) {}

V7Data& V7Data::operator=(const V7Data& other)
{
    if (this != &other) {
        inner = other.inner->box_clone();
        shape = other.shape;
    }
    return *this;
}

rust::Vec<uint8_t> V7Data::GetLegacyTransparent() const
{
    return inner->legacy_transparent();
}

rust::Box<sapling::Bundle> V7Data::GetSaplingBundle() const
{
    return inner->sapling_bundle();
}

rust::Box<orchard_bundle::Bundle> V7Data::GetOrchardBundle() const
{
    return inner->orchard_bundle();
}

rust::Box<orchard_bundle::Bundle> V7Data::GetIronwoodBundle() const
{
    return inner->ironwood_bundle();
}
