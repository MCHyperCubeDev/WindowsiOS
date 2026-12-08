#include <array>
#include <cstdio>
#include <utility>

#include "dxbc/dxbc_signature.h"

int main() {
    using dxbc_spv::dxbc::SignatureEntry;
    using dxbc_spv::dxbc::SignatureSysval;
    using dxbc_spv::ir::ScalarType;
    const std::array<std::pair<ScalarType, ScalarType>, 7> cases = {{
        {ScalarType::eMinF10, ScalarType::eF32},
        {ScalarType::eMinF16, ScalarType::eF32},
        {ScalarType::eMinI16, ScalarType::eI32},
        {ScalarType::eMinU16, ScalarType::eU32},
        {ScalarType::eF32, ScalarType::eF32},
        {ScalarType::eI32, ScalarType::eI32},
        {ScalarType::eBool, ScalarType::eBool},
    }};
    for (const auto& [rawType, interfaceType] : cases) {
        const SignatureEntry signature(
            "TEXCOORD", 0, 0, 0, 0xf, SignatureSysval::eNone, rawType);
        if (signature.getScalarType() != interfaceType ||
            signature.getVectorType().getBaseType() != interfaceType ||
            signature.getRawScalarType() != rawType) {
            std::fprintf(stderr, "FAIL: raw=%u interface=%u expected=%u\n",
                unsigned(rawType), unsigned(signature.getScalarType()), unsigned(interfaceType));
            return 1;
        }
    }
    std::puts("PASS: shader IO normalization preserves raw arithmetic precision");
    return 0;
}
