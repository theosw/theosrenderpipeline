#pragma once
#include <cstddef>
#include <ostream>
#include <span>
namespace TheosRenderPipeline::DlssgPascal {
// Strip D3D12 row padding without reading beyond the mapped footprint.
inline bool WriteCaptureRows(std::ostream& out, std::span<const char> mapped,
    std::size_t offset, std::size_t pitch, std::size_t width, std::size_t height) {
    if (!width || !height || offset > mapped.size() || width > pitch / 4) return false;
    const auto rowBytes=width*4, available=mapped.size()-offset;
    if (rowBytes>available || height-1>(available-rowBytes)/pitch) return false;
    for(std::size_t y=0;y<height;++y) out.write(mapped.data()+offset+y*pitch,rowBytes);
    return bool(out);
}
}
