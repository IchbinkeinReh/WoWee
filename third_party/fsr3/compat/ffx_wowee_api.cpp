// WoWee's stand-in for the SDK's api/internal/ffx_api.cpp, for FSR 3 frame
// generation. AMD's file chooses among the providers its non-public registry
// lists and a driver-side one (ffxProviderExternal, from the same tree). Here
// the registry is the two providers the frame generation needs, the frame
// generation swap chain for Vulkan and the frame generation itself; there is
// no driver-side provider. The entry points behave as AMD's do for them.
#include "../Kits/FidelityFX/api/include/ffx_api.h"
#include "../Kits/FidelityFX/api/internal/ffx_api_helper.h"
#include "../Kits/FidelityFX/api/internal/ffx_internal_types.h"
#include "../Kits/FidelityFX/api/internal/ffx_error.h"
#include "../Kits/FidelityFX/api/internal/ffx_provider.h"
#include "../Kits/FidelityFX/api/internal/ffx_message.h"
#include "../Kits/FidelityFX/framegeneration/fsr3/include/ffx_provider_fsr3framegeneration.h"
#include "../Kits/FidelityFX/framegeneration/fsr3/include/ffx_provider_fsr3framegenerationswapchain.h"

namespace {

// Neither provider asks anything of the device (IsSupported).
ffxProvider* providerFor(uint64_t descType) {
    ffxProvider* const providers[] = {
        &ffxProvider_Fsr3FrameGenerationSwapChain::GetInstance(),
        &ffxProvider_Fsr3FrameGeneration::GetInstance(),
    };
    for (ffxProvider* provider : providers) {
        if (provider->CanProvide(descType) && provider->IsSupported(nullptr)) return provider;
    }
    return nullptr;
}

}  // namespace

FFX_API_ENTRY ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc,
                                               const ffxAllocationCallbacks* memCb) {
    if (!desc || !context) return FFX_API_RETURN_ERROR_PARAMETER;
    *context = nullptr;
    Allocator alloc{memCb};
    ffxProvider* provider = providerFor(desc->type);
    if (!provider) return FFX_API_RETURN_NO_PROVIDER;
    return provider->CreateContext(context, desc, alloc);
}

FFX_API_ENTRY ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memCb) {
    if (!context) return FFX_API_RETURN_ERROR_PARAMETER;
    if (!*context) return FFX_API_RETURN_OK;
    Allocator alloc{memCb};
    return GetAssociatedProvider(*context)->DestroyContext(context, alloc);
}

FFX_API_ENTRY ffxReturnCode_t ffxConfigure(ffxContext* context, const ffxConfigureDescHeader* header) {
    if (!header) return FFX_API_RETURN_ERROR_PARAMETER;
    if (auto desc = ffx::DynamicCast<ffxConfigureDescGlobalDebug>(header)) {
        ffxSetPrintMessageCallback(reinterpret_cast<ffxMessageCallback>(desc->fpMessage), desc->debugLevel);
        return FFX_API_RETURN_OK;
    }
    if (!context || !*context) return FFX_API_RETURN_ERROR_PARAMETER;
    return GetAssociatedProvider(*context)->Configure(context, header);
}

FFX_API_ENTRY ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* header) {
    if (!header) return FFX_API_RETURN_ERROR_PARAMETER;
    ffxReturnCode_t retCode = FFX_API_RETURN_NO_PROVIDER;
    if (!context) {
        if (ffxProvider* provider = providerFor(header->type)) {
            retCode = provider->Query(nullptr, header);
        }
    } else {
        if (!*context) return FFX_API_RETURN_ERROR_PARAMETER;
        retCode = GetAssociatedProvider(*context)->Query(context, header);
    }
    return ffxQueryFallback(context, header, retCode);
}

FFX_API_ENTRY ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc) {
    if (!desc || !context || !*context) return FFX_API_RETURN_ERROR_PARAMETER;
    return GetAssociatedProvider(*context)->Dispatch(context, desc);
}
