#pragma once
#include <Windows.h>

namespace TheosRenderPipeline::DlssgPascal
{
    // Prepare/Finish are application-frame boundaries. The output callback
    // owns per-output composition, pacing, Present and feedback. Native indices
    // are never computed from the application buffer or from another output.
    template<class Prepare, class Pair, class Query, class Output, class Finish>
    HRESULT PresentApplication(Prepare prepare, Pair pair, Query query, Output output, Finish finish)
    {
        const auto prepared = prepare();
        if (FAILED(prepared)) return prepared;
        const bool generated = pair();
        HRESULT result = S_OK;
        for (unsigned i = 0; i < (generated ? 2u : 1u); ++i) {
            result = output(query(), generated, i);
            if (result != S_OK) break;
        }
        return finish(result);
    }
}
