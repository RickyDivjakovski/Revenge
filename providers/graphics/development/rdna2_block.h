#pragma once

#include <windows.h>
#include <string>

namespace revenge::development {
// Lower an authored little-endian GFX10.3 register program with forward-only
// scalar branches. HLSL receives v0, v1 and wave-uniform s0. The caller selects
// one live-out VGPR. A failure leaves the caller's source string intact.
HRESULT lower_rdna2_block(const void* bytes, size_t size, unsigned result_register, std::string& source);

// Lower one straight-line compute program with a private, dword-addressable
// LDS allocation. All threads must invoke the generated function in lockstep
// at group barriers, with full EXEC on entry. v0/v1 and uniform s0 retain the
// register-block ABI. The program supplies its own LDS initialization.
HRESULT lower_rdna2_workgroup(const void* bytes, size_t size, unsigned result_register,
    unsigned lds_words, std::string& source);
}
