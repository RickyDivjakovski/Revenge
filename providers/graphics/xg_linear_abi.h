#pragma once

#include <xg_xs.h>

namespace revenge::content::staged {
// The SDK header uses C++ declarations. Its DLL exposes these two names
// without decoration. Keep the ABI and link the staged names explicitly.
extern "C" HRESULT __cdecl XGCreateTextureComputer(const XG_RESOURCE_DESC*, XGTextureAddressComputer**);
extern "C" HRESULT __cdecl XGSuggestSwizzleMode(const XG_RESOURCE_DESC*, XG_SUGGEST_SWIZZLE_MODE_FLAGS, XG_TEXTURE_LAYOUT*);
}
